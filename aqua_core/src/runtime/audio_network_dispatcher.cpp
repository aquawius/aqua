#include "aqua/runtime/audio_network_dispatcher.h"

#include "aqua/logger/logger.h"
#include "aqua/net/udp/network_frame.h"
#include "aqua/runtime/runtime_config.h"

#include <chrono>
#include <cmath>

#include <memory>
#include <system_error>
#include <vector>

// Server 音频实时链诊断开关：drain_paced 每 tick 与每次发送都跑在 paced
// worker 线程上，同步日志破坏 pacing 精度，仅 debug 构建开启。
#ifndef AQUA_SERVER_RT_DEBUG_LOG
#define AQUA_SERVER_RT_DEBUG_LOG 0
#endif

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
    // （典型 3.6ms）完全失效——worker 一觉睡 15.6ms，队列必然涨到追赶深度，catchup
    // 一次性突发，接收端看到 20~33ms 周期性空隙（实测 Wi-Fi 链路 stall 日志证实）。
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
        }
        PaceWaiter(const PaceWaiter&) = delete;
        PaceWaiter& operator=(const PaceWaiter&) = delete;
        ~PaceWaiter()
        {
            if (timer_) {
                ::CloseHandle(timer_);
            }
            if (period_raised_) {
                ::timeEndPeriod(1);
            }
        }

        [[nodiscard]] const char* mode() const noexcept
        {
            return timer_ ? "high_res_timer"
                          : (period_raised_ ? "timeBeginPeriod(1ms)" : "sleep_until(default)");
        }

        void wait_until(std::chrono::steady_clock::time_point deadline) noexcept
        {
            if (!timer_) {
                std::this_thread::sleep_until(deadline);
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
                ::WaitForSingleObject(timer_, INFINITE);
            }
        }

    private:
        HANDLE timer_ = nullptr;
        bool period_raised_ = false;
    };
#else
    // Linux/Android 的睡眠精度（hrtimer）足够覆盖 ms 级 pacing，无需特殊处理。
    class PaceWaiter final {
    public:
        [[nodiscard]] const char* mode() const noexcept
        {
            return "sleep_until";
        }

        void wait_until(std::chrono::steady_clock::time_point deadline) noexcept
        {
            std::this_thread::sleep_until(deadline);
        }
    };
#endif

} // namespace

AudioNetworkDispatcher::AudioNetworkDispatcher(
    audio::AudioFrameQueue& queue, net::UdpServer& udp,
    std::unique_ptr<audio::MediaEncoder> encoder) noexcept
    : queue_(queue)
    , udp_(udp)
    , encoder_(std::move(encoder))
{
    // encoder 为空 = 格式/几何在构造期就非法：start() 之前上层会拒绝，
    // 这里只留一条日志，worker 侧 encode 会全部计入 encode_failures。
    log_debug_fmt("AudioNetworkDispatcher configured: queue_capacity={} packet_frames={} frame_bytes={} slot_bytes={} codec={}",
        queue_.capacity_slots(), queue_.frame_count(), queue_.frame_bytes(), queue_.slot_bytes(),
        encoder_ ? audio::media_codec_kind_name(encoder_->codec()) : "none");
}

AudioNetworkDispatcher::~AudioNetworkDispatcher()
{
    stop();
}

bool AudioNetworkDispatcher::start()
{
    if (worker_.joinable()) {
        log_warn("AudioNetworkDispatcher::start called while already running");
        return false;
    }
    try {
        worker_ = std::jthread([this](std::stop_token st) {
            // stop 请求 → 唤醒 wait：worker 大部分时间阻塞在 wake_generation_.wait()，
            // 不唤醒就会一直睡到下一帧到达才退出。
            std::stop_callback cb(st, [this] {
                wake_generation_.fetch_add(1, std::memory_order_release);
                wake_generation_.notify_all();
            });
            run(st);
        });
        log_debug("AudioNetworkDispatcher started");
        return true;
    } catch (const std::system_error& e) {
        log_error_fmt("AudioNetworkDispatcher: failed to start worker thread: {}", format_exception_message(e));
        return false;
    } catch (...) {
        log_error("AudioNetworkDispatcher: failed to start worker thread");
        return false;
    }
}

void AudioNetworkDispatcher::stop() noexcept
{
    // request_stop() 同步执行线程体内注册的 stop_callback（唤醒 wake_generation_ 等待）。
    worker_.request_stop();
    if (worker_.joinable()) {
        worker_.join();
    }
    log_debug_fmt("AudioNetworkDispatcher stopped (paced_sends={} catchup_drains={} wakeups={})",
        paced_sends_.load(std::memory_order_relaxed),
        catchup_drains_.load(std::memory_order_relaxed),
        worker_wakeups_.load(std::memory_order_relaxed));
}

void AudioNetworkDispatcher::publish_from_realtime(bool should_notify) noexcept
{
    published_frames_.fetch_add(1, std::memory_order_relaxed);
    wake_generation_.fetch_add(1, std::memory_order_release);
#if AQUA_SERVER_RT_DEBUG_LOG
    // 采集线程 → paced worker 的交接点：本帧是否真的唤醒了 worker
    // （notify 由队列“从空到非空”的边沿决定），以及交接时压着几包。
    // 这一行把“采集在产”和“worker 在发”两段接起来——只看到 sent 行
    // 却看不到 publish 行，说明采集侧根本没交付。
    log_trace_fmt("ServerRT publish: notify={} queue_depth={}",
        should_notify ? 1 : 0, queue_.size_slots());
#endif
    if (should_notify) {
        wake_generation_.notify_one();
    }
}

void AudioNetworkDispatcher::run(std::stop_token st) noexcept
{
    log_debug("AudioNetworkDispatcher worker entered");
    const bool paced = pacing_interval_ > std::chrono::nanoseconds::zero();
    PaceWaiter pace_waiter;
#ifdef _WIN32
    // 只报告，不改：EcoQoS 会把定时器量化、降低线程被调度机会，而 diag 线程的
    // 1 s 周期对此完全不敏感。exec_speed_state=1 表示进程被降级；-1 表示查询失败，
    // 必须与"查到但未开启（0）"分开。
    {
        PROCESS_POWER_THROTTLING_STATE pts { };
        pts.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        const auto query_ok = ::GetProcessInformation(::GetCurrentProcess(),
                                 ProcessPowerThrottling, &pts,
                                 static_cast<DWORD>(sizeof(pts)))
            != FALSE;
        // 立刻取错误码：下面日志的实参里还有 GetPriorityClass / GetThreadPriority，
        // 它们会覆盖 GetLastError，所以必须在这调用之后、任何其它调用之前抓。
        // 87 = ERROR_INVALID_PARAMETER（参数/结构不被接受），50 = ERROR_NOT_SUPPORTED
        // （系统不支持该信息类）—— 两者含义不同，不能合并成"查询失败"。
        const auto query_err = query_ok ? 0u : static_cast<unsigned>(::GetLastError());
        const auto ctl_on = query_ok
            && (pts.ControlMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED) != 0;
        const auto state_on = query_ok
            && (pts.StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED) != 0;
        log_info_fmt(
            "dispatcher worker: priority_class={} thread_priority={} throttling_query={} err={} "
            "exec_speed_ctl={} exec_speed_state={} wait_mode={}",
            static_cast<int>(::GetPriorityClass(::GetCurrentProcess())),
            static_cast<int>(::GetThreadPriority(::GetCurrentThread())),
            query_ok ? 1 : 0,
            query_err,
            query_ok ? (ctl_on ? 1 : 0) : -1,
            query_ok ? (state_on ? 1 : 0) : -1,
            pace_waiter.mode());
    }
#endif

    if (paced) {
        log_debug_fmt("AudioNetworkDispatcher pacing enabled: interval={}ns wait_mode={}",
            pacing_interval_.count(), pace_waiter.mode());
    }
    auto next_send = std::chrono::steady_clock::now();
    while (!st.stop_requested()) {
        if (paced) {
            drain_paced(next_send);
        } else {
            drain();
        }
        if (!queue_.empty()) {
            if (paced) {
                // 队列未空但未到发送时刻：睡到下一时刻（间隔有界，stop 至多
                // 晚一个 packet 周期被观察到；期间到达的新帧留在队列里摊平）。
                // Windows 上必须走高精度等待，否则 15.6ms 粒度会量化掉 pacing。
                const auto now = std::chrono::steady_clock::now();
                if (now < next_send) {
                    const auto ahead = next_send - now;
                    note_max_ns(pace_ahead_max_ns_, ahead);
                    pace_waiter.wait_until(next_send);
                    const auto after = std::chrono::steady_clock::now();
                    note_max_ns(pace_dur_max_ns_, after - now);
                    if (after > next_send) {
                        note_max_ns(pace_late_max_ns_, after - next_send);
                    }
                }
            }
            continue;
        }

        const auto observed = wake_generation_.load(std::memory_order_acquire);
        if (queue_.empty() && !st.stop_requested()) {
            const auto cv_enter = std::chrono::steady_clock::now();
            wake_generation_.wait(observed, std::memory_order_acquire);
            note_max_ns(cv_dur_max_ns_, std::chrono::steady_clock::now() - cv_enter);
            worker_wakeups_.fetch_add(1, std::memory_order_relaxed);
            // 队列睡空**不**重置时刻表：媒体时间排程的相位必须跨 capture block
            // 保持连续，否则接收端看到的到达间隔会随每个 block 漂移。
        }
    }
    drain();
    log_debug("AudioNetworkDispatcher worker exited");
}

// pacing 出队：队列深度达到追赶阈值便进入追赶模式。成因可能是生产突发、调度延迟
// 或长时间无 client 后堆积；阈值触发本身不能证明 worker 被饿死。追赶后按迟滞低水位
// 退出并重锚时刻表；低于阈值的稳态 burst 不会触发。
// 正常路径走绝对时刻表（next_send += interval）：<一个间隔的唤醒延迟不累积；
// 允许按绝对时刻表补发的欠账最多为 DISPATCH_PACING_MAX_CATCHUP_SENDS 个包周期，
// 超出后重锚；该值不是单次 drain 的发送包数上限。
std::chrono::steady_clock::time_point AudioNetworkDispatcher::next_send_from_media(
    std::chrono::steady_clock::time_point now) noexcept
{
    if (!pacing_anchored_ || ns_per_frame_ <= 0 || queue_.frame_count() == 0) {
        return now + pacing_interval_;
    }
    const auto next_ts = last_sent_timestamp_ + queue_.frame_count();
    const auto delta_frames = static_cast<std::int64_t>(next_ts - pacing_anchor_ts_);
    const auto due = pacing_anchor_wall_ + std::chrono::nanoseconds(delta_frames * ns_per_frame_);
    // 与当前时刻偏离过多 = 时钟跳变 / 长时间停顿：就地重锚，避免追赶风暴。
    const auto slack = pacing_interval_ * config::DISPATCH_PACING_MAX_CATCHUP_SENDS;
    if (due < now - slack || due > now + std::chrono::milliseconds(500)) {
        note_reanchor();
        pacing_anchor_wall_ = now;
        pacing_anchor_ts_ = next_ts;
        return now + pacing_interval_;
    }
    return due;
}

void AudioNetworkDispatcher::drain_paced(
    std::chrono::steady_clock::time_point& next_send) noexcept
{
    // 追赶模式的迟滞：高水位进、低水位出。只用"低于阈值就停"会留下永久残积
    // （正常路径的发送速率 == 到达速率，队列永远不会自己排空），代价是
    // (阈值-1) 个包周期的**永久**附加延迟。语义见 runtime_config.h 的
    // DISPATCH_PACING_CATCHUP_LOW_WATER_SLOTS。
    if (queue_.size_slots() >= catchup_depth_slots_
        && !catchup_active_.load(std::memory_order_relaxed)) {
        catchup_active_.store(true, std::memory_order_relaxed);
        note_catchup_entry();
    }
    if (catchup_active_.load(std::memory_order_relaxed)) {
        // 追赶：按 CATCHUP_SPEEDUP 倍速逐包排空（间隔缩短为 interval/SPEEDUP，
        // 净排空速率 = (SPEEDUP-1) × 正常速率）。刻意**不**一次性 drain()：整批
        // 背靠背打出只是把突发从发送端搬到接收端（8 个包挤在 <1ms 内到达会把
        // 接收端抖动估计瞬间抬高），与pacing 的意图自相矛盾。加速排空既不留住
        // 积压，也保持到达间隔平滑。
        const auto now = std::chrono::steady_clock::now();
        if (now < next_send) {
            return;
        }
        if (send_one()) {
            note_batch(1);
            catchup_drains_.fetch_add(1, std::memory_order_relaxed);
            paced_sends_.fetch_add(1, std::memory_order_relaxed);
            if (queue_.size_slots() <= catchup_low_water_slots_) {
                catchup_active_.store(false, std::memory_order_relaxed);
                // 追赶改变了节奏，回到正常表时以当前媒体时间重锚。
                schedule_reanchor_ = true;
                note_reanchor();
            }
            next_send = now
                + pacing_interval_ / config::DISPATCH_PACING_CATCHUP_SPEEDUP;
#if AQUA_SERVER_RT_DEBUG_LOG
            log_trace_fmt("ServerRT catchup send: queue_left={} catchup_active={}",
                queue_.size_slots(), catchup_active_.load(std::memory_order_relaxed));
#endif
        } else {
            // 队列已空：退出追赶，交回正常绝对时刻表。
            catchup_active_.store(false, std::memory_order_relaxed);
        }
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < next_send) {
        return; // 未到发送时刻：帧留在队列里，burst 由此摊平
    }
    // 欠账钳制：时刻表最旧只允许落后 MAX_CATCHUP_SENDS 个间隔——长期队列空转
    // （无帧可发）不会把"信用"攒成恢复后的一次性大突发。
    const auto earliest = now - pacing_interval_ * config::DISPATCH_PACING_MAX_CATCHUP_SENDS;
    if (next_send < earliest) {
        next_send = earliest;
        note_debt_clamp();
    }
#if AQUA_SERVER_RT_DEBUG_LOG
    std::uint32_t paced_batch = 0;
#endif
    std::uint32_t batch = 0;
    while (next_send <= now) {
        // 排程欠账：本包的时刻表时刻已经过去多久（now - scheduled）。
        // 只在真正要发时记一次，RT 侧成本是两次读钟 + 一次分桶。
        const auto before_send = std::chrono::steady_clock::now();
        const auto debt_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            before_send - next_send).count();
        if (debt_ns > 0) {
            note_debt(static_cast<std::uint64_t>(debt_ns));
        }
        if (!send_one()) {
            break; // 队列空：时刻表留在原地，新帧到达时按欠账上限补发
        }
        ++batch;
        const auto sent_at = std::chrono::steady_clock::now();
        next_send = schedule_reanchor_ ? (sent_at + pacing_interval_)
                                     : next_send_from_media(sent_at);
        paced_sends_.fetch_add(1, std::memory_order_relaxed);
#if AQUA_SERVER_RT_DEBUG_LOG
        ++paced_batch;
#endif
    }
    note_batch(batch);
#if AQUA_SERVER_RT_DEBUG_LOG
    // 4) 分批发送：本 tick 发出几个、队列还剩几个（空转 tick 静默）。
    if (paced_batch != 0) {
        log_trace_fmt("ServerRT paced batch: sent={} queue_left={}",
            paced_batch, queue_.size_slots());
    }
#endif
}

void AudioNetworkDispatcher::drain() noexcept
{
    while (send_one()) {
    }
}

AudioNetworkDispatcher::DispatchWaitStats AudioNetworkDispatcher::take_dispatch_wait_stats() const noexcept
{
    DispatchWaitStats stats { };
    const auto count = dispatch_wait_count_.exchange(0, std::memory_order_relaxed);
    const auto sum = dispatch_wait_sum_ns_.exchange(0, std::memory_order_relaxed);
    stats.max_ms = static_cast<double>(
        dispatch_wait_max_ns_.exchange(0, std::memory_order_relaxed)) / 1.0e6;
    if (count != 0) {
        stats.mean_ms = static_cast<double>(sum) / static_cast<double>(count) / 1.0e6;
        const auto target = static_cast<std::uint64_t>(static_cast<double>(count) * 0.99);
        std::uint64_t cumulative = 0;
        for (std::size_t i = 0; i < kWaitBuckets; ++i) {
            cumulative += dispatch_wait_hist_[i].exchange(0, std::memory_order_relaxed);
            if (cumulative >= target) {
                stats.p99_ms = static_cast<double>(i) + 0.5;
                break;
            }
        }
    } else {
        for (auto& bucket : dispatch_wait_hist_) {
            bucket.store(0, std::memory_order_relaxed);
        }
    }
    {
        const auto count = block_age_count_.exchange(0, std::memory_order_relaxed);
        const auto sum = block_age_sum_ns_.exchange(0, std::memory_order_relaxed);
        if (count != 0) {
            stats.block_age_mean_ms = static_cast<double>(sum) / static_cast<double>(count) / 1.0e6;
            const auto target = static_cast<std::uint64_t>(static_cast<double>(count) * 0.99);
            std::uint64_t cumulative = 0;
            for (std::size_t i = 0; i < kWaitBuckets; ++i) {
                cumulative += block_age_hist_[i].exchange(0, std::memory_order_relaxed);
                if (cumulative >= target) {
                    stats.block_age_p99_ms = static_cast<double>(i) + 0.5;
                    break;
                }
            }
        } else {
            for (auto& bucket : block_age_hist_) {
                bucket.store(0, std::memory_order_relaxed);
            }
        }
    }
    return stats;
}

namespace {
template <std::size_t N>
double histogram_percentile(const std::array<std::uint32_t, N>& hist,
    std::uint64_t count, double q, double bucket_units) noexcept
{
    if (count == 0) {
        return 0.0;
    }
    const auto target = static_cast<std::uint64_t>(std::ceil(static_cast<double>(count) * q));
    std::uint64_t cumulative = 0;
    for (std::size_t i = 0; i < N; ++i) {
        cumulative += hist[i];
        if (cumulative >= target) {
            return static_cast<double>(i) * bucket_units;
        }
    }
    return static_cast<double>(N - 1) * bucket_units;
}

template <std::size_t N>
double histogram_mean(const std::array<std::uint32_t, N>& hist,
    std::uint64_t count, double bucket_units) noexcept
{
    if (count == 0) {
        return 0.0;
    }
    double weighted = 0.0;
    for (std::size_t i = 0; i < N; ++i) {
        weighted += static_cast<double>(i) * static_cast<double>(
            hist[i]);
    }
    return weighted / static_cast<double>(count) * bucket_units;
}

template <std::size_t N>
std::uint32_t histogram_peak(const std::array<std::uint32_t, N>& hist) noexcept
{
    for (std::size_t i = N; i-- > 0;) {
        if (hist[i] != 0) {
            return static_cast<std::uint32_t>(i);
        }
    }
    return 0;
}

template <std::size_t N>
std::uint64_t histogram_count(const std::array<std::uint32_t, N>& hist) noexcept
{
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < N; ++i) {
        total += hist[i];
    }
    return total;
}

template <std::size_t N>
std::array<std::uint32_t, N> exchange_histogram(
    std::array<std::atomic<std::uint32_t>, N>& hist) noexcept
{
    std::array<std::uint32_t, N> values { };
    for (std::size_t i = 0; i < N; ++i) {
        values[i] = hist[i].exchange(0, std::memory_order_relaxed);
    }
    return values;
}
} // namespace

void AudioNetworkDispatcher::note_enqueue_depth(std::uint32_t before_slots,
    std::uint32_t after_slots) noexcept
{
    // before = push 前、after = 发布后 producer 游标快照（可能为 0：consumer 立刻取走）。
    const auto before = std::min<std::uint32_t>(before_slots, static_cast<std::uint32_t>(kDepthBuckets - 1));
    const auto after = std::min<std::uint32_t>(after_slots, static_cast<std::uint32_t>(kDepthBuckets - 1));
    enq_pre_depth_hist_[before].fetch_add(1, std::memory_order_relaxed);
    enq_post_hist_[after].fetch_add(1, std::memory_order_relaxed);
}

void AudioNetworkDispatcher::note_dequeue_depth(std::uint32_t slots) noexcept
{
    // 采样点是 consume callback 之前的 tail/head 快照，**包含**本次要处理的帧。
    const auto bucket = std::min<std::uint32_t>(slots, static_cast<std::uint32_t>(kDepthBuckets - 1));
    deq_start_hist_[bucket].fetch_add(1, std::memory_order_relaxed);
}

void AudioNetworkDispatcher::note_debt(std::uint64_t debt_ns) noexcept
{
    debt_sum_ns_.fetch_add(debt_ns, std::memory_order_relaxed);
    std::uint64_t previous = debt_max_ns_.load(std::memory_order_relaxed);
    while (debt_ns > previous
        && !debt_max_ns_.compare_exchange_weak(previous, debt_ns,
            std::memory_order_relaxed, std::memory_order_relaxed)) {
    }
    const auto bucket = std::min<std::uint64_t>(debt_ns / 100000u, kDebtBuckets - 1);
    debt_hist_[static_cast<std::size_t>(bucket)].fetch_add(1, std::memory_order_relaxed);
}

void AudioNetworkDispatcher::note_batch(std::uint32_t packets) noexcept
{
    if (packets == 0) {
        return;
    }
    const auto bucket = std::min<std::uint32_t>(packets, static_cast<std::uint32_t>(kBatchBuckets - 1));
    batch_hist_[bucket].fetch_add(1, std::memory_order_relaxed);
}

AudioNetworkDispatcher::WindowStats AudioNetworkDispatcher::take_window_stats() const noexcept
{
    WindowStats stats;
    const auto enq_hist = exchange_histogram(enq_post_hist_);
    const auto enq_pre_hist = exchange_histogram(enq_pre_depth_hist_);
    const auto deq_hist = exchange_histogram(deq_start_hist_);
    const auto debt_hist = exchange_histogram(debt_hist_);
    const auto batch_hist = exchange_histogram(batch_hist_);
    const auto enqCount = histogram_count(enq_hist);
    const auto enqPreCount = histogram_count(enq_pre_hist);
    const auto deqCount = histogram_count(deq_hist);
    stats.enq_samples = enqCount;
    stats.enq_post_mean = histogram_mean(enq_hist, enqCount, 1.0);
    stats.enq_post_p50 = histogram_percentile(enq_hist, enqCount, 0.50, 1.0);
    stats.enq_post_p99 = histogram_percentile(enq_hist, enqCount, 0.99, 1.0);
    stats.enq_post_peak = histogram_peak(enq_hist);
    stats.enq_pre_mean = histogram_mean(enq_pre_hist, enqPreCount, 1.0);
    stats.enq_pre_p50 = histogram_percentile(enq_pre_hist, enqPreCount, 0.50, 1.0);
    stats.enq_pre_p99 = histogram_percentile(enq_pre_hist, enqPreCount, 0.99, 1.0);
    stats.enq_pre_peak = histogram_peak(enq_pre_hist);
    stats.deq_start_samples = deqCount;
    stats.deq_start_mean = histogram_mean(deq_hist, deqCount, 1.0);
    stats.deq_start_p50 = histogram_percentile(deq_hist, deqCount, 0.50, 1.0);
    stats.deq_start_p99 = histogram_percentile(deq_hist, deqCount, 0.99, 1.0);
    stats.deq_start_peak = histogram_peak(deq_hist);
    const auto debtCount = histogram_count(debt_hist);
    const auto debtSum = debt_sum_ns_.exchange(0, std::memory_order_relaxed);
    stats.debt_samples = debtCount;
    stats.debt_mean_us = debtCount == 0 ? 0.0
        : static_cast<double>(debtSum) / static_cast<double>(debtCount) / 1000.0;
    stats.debt_p50_us = histogram_percentile(debt_hist, debtCount, 0.50, 100.0);
    stats.debt_p99_us = histogram_percentile(debt_hist, debtCount, 0.99, 100.0);
    stats.debt_max_us = static_cast<double>(debt_max_ns_.exchange(0, std::memory_order_relaxed)) / 1000.0;
    stats.batch_max = histogram_peak(batch_hist);
    stats.reanchor_count = reanchor_count_.exchange(0, std::memory_order_relaxed);
    stats.debt_clamp_count = debt_clamp_count_.exchange(0, std::memory_order_relaxed);
    stats.catchup_entries = catchup_entry_count_.exchange(0, std::memory_order_relaxed);
    stats.pace_ahead_max_ms = static_cast<double>(pace_ahead_max_ns_.exchange(0, std::memory_order_relaxed)) / 1000000.0;
    stats.pace_dur_max_ms = static_cast<double>(pace_dur_max_ns_.exchange(0, std::memory_order_relaxed)) / 1000000.0;
    stats.pace_late_max_ms = static_cast<double>(pace_late_max_ns_.exchange(0, std::memory_order_relaxed)) / 1000000.0;
    stats.cv_dur_max_ms = static_cast<double>(cv_dur_max_ns_.exchange(0, std::memory_order_relaxed)) / 1000000.0;
    stats.send_max_ms = static_cast<double>(send_max_ns_.exchange(0, std::memory_order_relaxed)) / 1000000.0;
    return stats;
}

bool AudioNetworkDispatcher::send_one() noexcept
{
    // 单次发送的墙钟耗时（含 encode / make_shared / 入队）：三个调用点共用这一处，
    // 不能只在 catchup 分支埋——稳态每拍走的是绝对时刻表那条。
    struct SendTimer {
        AudioNetworkDispatcher& owner;
        std::chrono::steady_clock::time_point enter { std::chrono::steady_clock::now() };
        ~SendTimer()
        {
            note_max_ns(owner.send_max_ns_,
                std::chrono::steady_clock::now() - enter);
        }
    } send_timer { *this };
    return queue_.consume_one_timed([this](const audio::AudioFrame& frame, std::uint64_t enqueue_ns,
                                        std::uint32_t depth_at_dequeue) noexcept {
        // depth_at_dequeue = callback 前 tail/head 快照，**包含**正在交给本次 callback 的这一帧。
        // 这就是"出队时的队列深度"（采样点明确写在这里，别处不要重复算）。
        note_dequeue_depth(depth_at_dequeue);
        // 入队到 dispatcher dequeue/start；不含后续 codec encode 和 socket send。
        if (enqueue_ns != 0) {
            const auto now_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                    .count());
            if (now_ns > enqueue_ns) {
                const auto wait_ns = now_ns - enqueue_ns;
                dispatch_wait_sum_ns_.fetch_add(wait_ns, std::memory_order_relaxed);
                dispatch_wait_count_.fetch_add(1, std::memory_order_relaxed);
                std::uint64_t previous = dispatch_wait_max_ns_.load(std::memory_order_relaxed);
                while (wait_ns > previous
                    && !dispatch_wait_max_ns_.compare_exchange_weak(previous, wait_ns,
                        std::memory_order_relaxed, std::memory_order_relaxed)) {
                }
                const auto bucket = static_cast<std::size_t>(
                    std::min<std::uint64_t>(wait_ns / 1000000u, kWaitBuckets - 1));
                dispatch_wait_hist_[bucket].fetch_add(1, std::memory_order_relaxed);
            }
        }
        try {
            const auto seq16 = static_cast<std::uint16_t>(frame.sequence & 0xFFFF);
            const auto timestamp = static_cast<std::uint32_t>(
                frame.timestamp + rtp_timestamp_offset_);
            if (!send_sequence_initialized_) {
                next_send_sequence_ = seq16;
                send_sequence_initialized_ = true;
            }
            std::vector<std::byte> wire;
            std::size_t payload_bytes = 0;
            // 一帧可能大于一个 datagram（打包时长取代 F 之后，5 ms 立体声 f32 就是 1920 B）。
            // 分片规则照 RTP：seq 逐 datagram +1、同帧共享 timestamp、frag_index/frag_count
            // 描述位置。这里用**独立的发送序号**，因为 frame.sequence 是"帧"的序号，
            // 而 wire seq 的语义是"datagram"。
            std::uint16_t send_seq = 0;
            if (frame.kind == audio::AudioFrameKind::SilenceMarker) {
                // 源静默：零负载时间线标记，**不经过编码器**——编码器不该见到假样本。
                send_seq = next_send_sequence_++;
                wire = net::NetworkFrame::timeline_marker(send_seq, timestamp, rtp_ssrc_).encode();
                silence_markers_.fetch_add(1, std::memory_order_relaxed);
            } else {
                // 编码边界：队列里是定长 PCM，payload 的字节数与编码由 encoder 决定；
                // RTP 头仍只携带 seq + 媒体 timestamp（源停顿允许跳变，不得用 seq×F 推导）。
                const auto payload
                    = encoder_ ? encoder_->encode(frame) : std::span<const std::byte> { };
                if (payload.empty()) {
                    encode_failures_.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                payload_bytes = payload.size();
                const auto payload_type = encoder_->codec() == audio::MediaCodecKind::Opus
                    ? net::kRtpPayloadTypeOpus
                    : net::kRtpPayloadTypePcm;
                const auto budget = aqua::config::UDP_AUDIO_PAYLOAD_BYTES;
                const auto fragment_count = static_cast<std::uint8_t>(
                    payload_bytes == 0 ? 1 : (payload_bytes + budget - 1) / budget);
                if (fragment_count <= 1) {
                    send_seq = next_send_sequence_++;
                    wire = net::NetworkFrame::audio(
                        send_seq, timestamp, rtp_ssrc_, payload, payload_type)
                               .encode();
                } else {
                    // 逐片广播：每片是一个独立 datagram，seq 连续、timestamp 相同。
                    // 任一片丢失 → 接收端整帧作废（计数为一次丢帧，不是 N 次）。
                    bool fragment_failed = false;
                    for (std::uint8_t index = 0; index < fragment_count; ++index) {
                        const std::size_t begin = static_cast<std::size_t>(index) * budget;
                        const std::size_t take = std::min<std::size_t>(
                            budget, payload_bytes - begin);
                        const auto piece = payload.subspan(begin, take);
                        const auto fragment_seq = next_send_sequence_++;
                        auto fragment_wire = net::NetworkFrame::audio(fragment_seq, timestamp,
                            rtp_ssrc_, piece, payload_type, index, fragment_count)
                                                 .encode();
                        if (fragment_wire.empty()) {
                            fragment_failed = true;
                            break;
                        }
                        auto fragment_packet
                            = std::make_shared<const std::vector<std::byte>>(std::move(fragment_wire));
                        if (media_fanout_) {
                            (void)media_fanout_(fragment_packet);
                        }
                        const auto recipients = udp_.broadcast(std::move(fragment_packet));
                        if (!recipients.has_value()) {
                            fragment_failed = true;
                            break;
                        }
                        fragments_sent_.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (fragment_failed) {
                        dispatch_failures_.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                    frames_broadcast_.fetch_add(1, std::memory_order_relaxed);
                    frames_encoded_.fetch_add(1, std::memory_order_relaxed);
                    // 时间线排程与下面单包路径一致（块外统一处理，故此处直接返回）。
                    const bool contiguous_frag = have_last_sent_
                        && frame.timestamp == last_sent_timestamp_ + queue_.frame_count();
                    if (!contiguous_frag) {
                        if (have_last_sent_) {
                            note_reanchor();
                        }
                        pacing_anchor_wall_ = std::chrono::steady_clock::now();
                        pacing_anchor_ts_ = frame.timestamp;
                        pacing_anchored_ = true;
                    }
                    schedule_reanchor_ = !contiguous_frag;
                    last_sent_timestamp_ = frame.timestamp;
                    have_last_sent_ = true;
                    return;
                }
            }
            if (wire.empty()) {
                encode_failures_.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            auto packet = std::make_shared<const std::vector<std::byte>>(std::move(wire));
            frames_encoded_.fetch_add(1, std::memory_order_relaxed);
            if (log_level_enabled(LogLevel::Trace)) {
                log_trace_fmt("AudioNetworkDispatcher encoded audio frame: seq={} bytes={}",
                    frame.sequence, payload_bytes);
            }
            // TCP 订阅者先拿到同一份帧（packet 之后会被 move 给 UDP 广播）。
            if (media_fanout_) {
                (void)media_fanout_(packet);
            }
            const auto recipients = udp_.broadcast(std::move(packet));
            if (!recipients.has_value()) {
                dispatch_failures_.fetch_add(1, std::memory_order_relaxed);
            } else if (*recipients == 0) {
                frames_without_clients_.fetch_add(1, std::memory_order_relaxed);
            } else {
                frames_broadcast_.fetch_add(1, std::memory_order_relaxed);

            // 媒体时间排程：首帧 / 源断流（时间戳不连续）时重锚；连续帧沿用锚点。
            const bool contiguous = have_last_sent_
                && frame.timestamp == last_sent_timestamp_ + queue_.frame_count();
            if (!contiguous) {
                if (have_last_sent_) {
                    note_reanchor();
                }
                pacing_anchor_wall_ = std::chrono::steady_clock::now();
                pacing_anchor_ts_ = frame.timestamp;
                pacing_anchored_ = true;
            }
            schedule_reanchor_ = !contiguous;
            last_sent_timestamp_ = frame.timestamp;
            have_last_sent_ = true;
            }
#if AQUA_SERVER_RT_DEBUG_LOG
            // 5) 发送给了谁：本包送达几个 session（端点列表见 broadcast 的
            // 成员变化行；逐包打地址 274Hz×N 没人看）。-1 = broadcast 抛异常。
            log_trace_fmt("ServerRT sent: seq={} recipients={} queue_left={}",
                frame.sequence,
                recipients.has_value() ? static_cast<std::int64_t>(*recipients) : -1,
                queue_.size_slots());
#endif
        } catch (...) {
            encode_failures_.fetch_add(1, std::memory_order_relaxed);
        }
    });
}

} // namespace aqua::runtime
