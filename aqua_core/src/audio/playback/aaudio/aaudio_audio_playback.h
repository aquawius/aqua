#ifndef AQUA_AUDIO_PLAYBACK_AAUDIO_AUDIO_PLAYBACK_H
#define AQUA_AUDIO_PLAYBACK_AAUDIO_AUDIO_PLAYBACK_H

// AAudio 回放后端（Android）。
//
// 设计决议见 aqua_core/doc/aaudio_backend_design.md：
//   - 格式协商：请求 server 契约格式；open 后回读实际配置，编码/声道必须
//     一致（字节布局硬约束），采样率允许系统 SRC（水位机制吸收漂移）；
//   - LOW_LATENCY/NONE + SHARED 由 AudioPlaybackConfig::low_latency 选择，
//     framesPerCallback 自适应（0 = 设备原生 burst）；
//   - data callback 内禁止 close（AAudio 死锁）：错误路径只返回
//     AAUDIO_CALLBACK_RESULT_STOP，close 由控制线程 stop() 执行；
//   - error callback 发布 pending error（原子，供 data callback 观察后 STOP）
//     并即时投递 event callback（与 WASAPI 事件线程对等）：运行期错误必须
//     立刻进入 ClientRuntime 的错误驱动恢复，否则流死后无人感知
//     （JB 打满、永久静音）。
//
// 流归属（generation）：本实例被 PlaybackManager 复用跨越多次 stop/start，
// 而 AAudio 的 error callback **不与 close() 同步**（close 只保证 data
// callback 已返回），所以「上一条流的迟到讣告」是真实存在的。回调只拿到
// AAudioStream* 与 user_data，指针本身不能当身份令牌——close 之后新流完全
// 可能分配到同一地址（ABA）。因此 user_data 指向 per-stream 的 StreamSlot，
// 由本类持有并携带 generation：迟到回调据此被判为旧流并丢弃，绝不触碰
// running_ / pending_error_ / event_callback_。
// 槽位保留策略见 retired_slot_ 的注释。
//
// 线程模型：AAudio 内部 realtime 线程驱动 data callback（本类不创建音频
// 线程）；stop() 保证回调退出后才返回（AAudioStream_requestStop +
// AAudioStream_close 的同步语义）。

#include "aqua/audio/audio_stream_event.h"
#include "aqua/audio/playback/audio_playback.h"

#include <aaudio/AAudio.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace aqua::audio::aaudio {

class AAudioAudioPlayback final : public AudioPlayback {
public:
    explicit AAudioAudioPlayback(AudioDeviceManager& device_manager);
    ~AAudioAudioPlayback() override;

    AAudioAudioPlayback(const AAudioAudioPlayback&) = delete;
    AAudioAudioPlayback& operator=(const AAudioAudioPlayback&) = delete;

    std::expected<void, AudioError> start(
        const AudioPlaybackConfig& config,
        AudioPlaybackCallback callback,
        AudioPlaybackEventCallback event_callback = { }) noexcept override;

    [[nodiscard]] bool is_running() const noexcept override;

    [[nodiscard]] AudioStreamInfo stream_info() const noexcept override;

    [[nodiscard]] StreamGeneration generation() const noexcept override
    {
        return live_generation_.load(std::memory_order_acquire);
    }

    void stop() noexcept override;

private:
    // data callback 上下文：帧几何 + 应用回调。由所属 StreamSlot 持有。
    struct CallbackContext {
        AudioPlaybackCallback callback;
        // 帧几何（open 后回读，回调内只读）
        std::uint32_t frame_bytes = 0;
        // 数字静音字节（U8=0x80，其余=0x00；config.format.silence_byte()）
        std::byte silence_byte { 0 };
    };

    // 每条流的身份载体，作为 AAudio 的 user_data。回调只信任自己拿到的槽位，
    // 不从 this 上读「当前」状态——那正是流身份丢失的来源。
    struct StreamSlot {
        AAudioAudioPlayback* self = nullptr;
        StreamGeneration generation = kNoStreamGeneration;
        std::shared_ptr<CallbackContext> context;
    };

    static aaudio_data_callback_result_t on_data_callback(
        AAudioStream* stream, void* user_data, void* audio_data, int32_t num_frames) noexcept;

    static void on_error_callback(
        AAudioStream* stream, void* user_data, aaudio_result_t error) noexcept;

    void publish_error(AudioError error) noexcept;

    // 运行期致命错误的一次性上报（**仅 error callback 线程 / 控制线程**调用）：
    // 发布 pending error（data callback 观察后返回 STOP）、将 running_ 置 false
    // （is_running 如实反映流已死）、并即时调用 event_callback_ 进入错误驱动恢复。
    // fatal_reported_ 保证每次 start 生命周期内只投递一次；stop() 据此跳过重复投递。
    //
    // slot->generation 与 live_generation_ 不符时直接返回：那是已退役流的
    // 迟到讣告，绝不能让它把复用了本实例的新流标记为已死。
    void report_fatal_once(const StreamSlot& slot, AudioError error) noexcept;

    // P1 C6（WP-B.3）：data callback（RT）兜底路径的致命错误上报——**只做原子操作**
    // （generation 校验 + publish_error + running_=false），不拿 mutex、不同步回调、
    // 不打日志、不分配。事件投递交由 error callback 线程的 report_fatal_once 或
    // stop() 的 pending_error 投递路径完成（fatal_reported_ 的派发权不在 RT 抢占，
    // 否则 stop() 会因 claimed==false 跳过投递，事件永久丢失）。RT 侧随后返回 STOP。
    void report_fatal_rt(const StreamSlot& slot, AudioError error) noexcept;

    AudioDeviceManager& device_manager_;

    AAudioStream* stream_ = nullptr;

    // ---- 流身份 ----
    // generation_counter_ 单调递增，永不回绕复用；live_generation_ 是「当前
    // 被认领的流」，无流时为 kNoStreamGeneration。stop() 的**第一件事**就是
    // 把 live_generation_ 清零，此后任何迟到回调都在 generation 检查处被挡下，
    // 不会碰到下面即将被清空的 event_callback_（TOCTOU）。
    std::atomic<StreamGeneration> generation_counter_ { kNoStreamGeneration };
    std::atomic<StreamGeneration> live_generation_ { kNoStreamGeneration };
    // 当前流的槽位（user_data 指向它）。start() 创建，stop() 在 close 返回后
    // 降级为 retired。
    std::unique_ptr<StreamSlot> current_slot_;
    // 上一条流的槽位，保留到下一次 stop()。
    // 为什么必须保留：AAudio 的 error callback 不与 close() 同步，close 返回后
    // 仍可能有一次迟到投递，其 user_data 指向这块内存。保留一个世代即可覆盖
    // ——要出现「隔两代的迟到回调」，得跨过两次完整的 close()，而 close() 已经
    // 完成了流的销毁。有界（恒为 1 个槽位）且无 ABA。
    std::unique_ptr<StreamSlot> retired_slot_;
    // 迟到讣告计数（诊断）：非零即证明 provenance 过滤真的拦下了东西。
    std::atomic<std::uint64_t> stale_events_dropped_ { 0 };

    // 运行期事件回调：以 shared_ptr 持有，mutex 只保护指针本身。
    //
    // 为什么不能裸持一个 MoveOnlyFunction（原先的写法）：AAudio 的 error
    // callback **不与 AAudioStream_close 同步**——这正是 retired_slot_ 存在的
    // 前提。于是原先"先清 live_generation_ 挡住迟到回调，再清空回调"的论证是
    // 错的：一个已越过 generation 校验、并已在 fatal_reported_.exchange 上赢得
    // 派发权的回调，可能正执行在 event_callback_(...) 内部（目标是
    // ClientRuntime::on_playback_event，含日志写入与 asio::post，不是纳秒级），
    // 此时 stop() 清空成员就是在派发进行中析构它 —— UAF。
    //
    // 改成 shared_ptr：派发方在锁内拷一份引用、锁外调用；stop() 只把成员移出，
    // 目标在最后一个引用消失时才析构，必然晚于在途派发结束。锁只覆盖指针拷贝
    // （纳秒级）。P1 C6（WP-B.3）后派发方只剩 error callback 线程与控制线程
    // （stop()）——data callback（RT）兜底改走 report_fatal_rt（纯原子），不再
    // 在 RT 上获取本 mutex / 同步调用回调。
    std::shared_ptr<AudioPlaybackEventCallback> event_callback_;
    mutable std::mutex event_callback_mutex_;

    // event_callback_ 的三个唯一入口（见上方注释：锁只保护指针，不覆盖调用）。
    void set_event_callback(AudioPlaybackEventCallback callback) noexcept;
    void clear_event_callback() noexcept;
    void dispatch_event(const AudioStreamEvent& event) noexcept;

    std::atomic<AudioError> pending_error_ { AudioError::None };
    // 本次 start 生命周期内致命错误是否已即时投递。**两侧都必须用 exchange 抢**：
    // report_fatal_once 用 exchange，stop() 若用 load()+store() 就不是原子声明，
    // 两个线程可以同时看到 false 并各投递一次（一次物理错误产生两个事件，上层
    // 据此做两次恢复）。
    std::atomic<bool> fatal_reported_ { false };

    std::atomic<bool> running_ { false };

    // stream_info() 原子缓存：start() 在控制线程写入（open 后回读一次），
    // stop() 清零；任意线程 relaxed 读，近似一致性满足诊断用途。
    std::atomic<std::uint32_t> info_sample_rate_ { 0 };
    std::atomic<std::uint32_t> info_channels_ { 0 };
    std::atomic<std::int32_t> info_performance_mode_ { 0 };
    std::atomic<std::uint32_t> info_frames_per_burst_ { 0 };
    std::atomic<std::uint32_t> info_buffer_capacity_ { 0 };
    // 真实 buffer size（帧）：AAudio 的输出延迟由它决定（capacity 只是天花板）。
    std::atomic<std::uint32_t> info_buffer_size_ { 0 };
    // 累计写入帧数：与设备已播位置相减 = 输出缓冲里压了多少帧（输出侧延迟地板）。
    // AAudio 回调线程累加，诊断线程读。
    std::atomic<std::uint64_t> stats_frames_written_ { 0 };
    // 输出缓冲里压了多少帧：由 data callback 在**采样时刻就地相减**后写入
    // （写入数 − 设备已播位置）。分开相减会放大陈旧偏差，故在采样点算好再存。
    // 0 = 尚未取到。
    std::atomic<std::uint32_t> info_output_buffering_frames_ { 0 };
    // 运行期统计（data callback 线程写，stream_info() relaxed 读）：
    // callback 数每 data callback 递增；xrun 每 64 次回调采样一次
    // AAudioStream_getXRunCount（RT 上节流，避免每次回调做 native 调用）。
    std::atomic<std::uint64_t> stats_callback_count_ { 0 };
    std::atomic<std::uint64_t> stats_xrun_count_ { 0 };
    // 回调开销（2026-10-20）：frame_callback 前后两次 steady_clock，ns 口径。
    // overruns = cost > burst 时长 的次数（这一拍来不及）。
    std::atomic<std::uint64_t> stats_callback_cost_ns_ { 0 };
    std::atomic<std::uint64_t> stats_callback_cost_max_ns_ { 0 };
    std::atomic<std::uint64_t> stats_callback_overruns_ { 0 };
    std::atomic<std::uint64_t> stats_period_ns_ { 0 }; // burst 时长（start 时算一次）

    // 实际输出设备回读（"android:N"；playback_switching_design.md §8）：
    // 字符串不能原子化，mutex 保护诊断冷路径。
    mutable std::mutex info_device_mutex_;
    std::string info_device_id_;
};

} // namespace aqua::audio::aaudio

#endif // AQUA_AUDIO_PLAYBACK_AAUDIO_AUDIO_PLAYBACK_H
