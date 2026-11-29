#ifndef AQUA_AUDIO_PLAYBACK_AAUDIO_AAUDIO_STREAM_STATE_H
#define AQUA_AUDIO_PLAYBACK_AAUDIO_AAUDIO_STREAM_STATE_H

// AAudio error callback 的可保活状态。error callback 不与 close() 同步，因此
// 不能通过 user_data 解引用由播放器持有的 StreamSlot，也不能保存裸 self。
// 本状态由注册表与播放器共同持有；回调先在锁内拷贝 shared_ptr，再在锁外使用。

#include "aqua/audio/audio_stream_event.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

struct AAudioStreamStruct;
using AAudioStream = AAudioStreamStruct;

namespace aqua::audio::aaudio::detail {

struct StreamState {
    explicit StreamState(StreamGeneration stream_generation) noexcept
        : generation(stream_generation)
    {
    }

    const StreamGeneration generation;
    std::atomic<bool> active { true };
    std::atomic<bool> running { false };
    std::atomic<AudioError> pending_error { AudioError::None };
    std::atomic<bool> fatal_reported { false };
    std::atomic<bool> error_dispatch_pending { false };
    std::atomic<std::uint64_t> stale_events_dropped { 0 };

    void retire() noexcept
    {
        // 与 report_fatal_once 串行化：要么 error 先发布并抢占派发权，要么
        // retire 先关门并让随后到达的 error 静默丢弃。RT 路径不拿这把锁。
        std::lock_guard lock(event_callback_mutex);
        active.store(false, std::memory_order_release);
        running.store(false, std::memory_order_release);
    }

    void set_event_callback(AudioStreamEventCallback callback) noexcept
    {
        std::lock_guard lock(event_callback_mutex);
        event_callback_ = callback
            ? std::make_shared<AudioStreamEventCallback>(std::move(callback))
            : nullptr;
    }

    void clear_event_callback() noexcept
    {
        std::lock_guard lock(event_callback_mutex);
        event_callback_.reset();
    }

    void report_fatal_rt(AudioError error) noexcept
    {
        // data callback（RT）：只做原子操作，不拿锁、不分配、不派发事件。
        if (error == AudioError::None) {
            return;
        }
        if (!active.load(std::memory_order_acquire)) {
            stale_events_dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        pending_error.store(error, std::memory_order_release);
        running.store(false, std::memory_order_release);
    }

    // 控制线程 stop() 调用：RT 兜底只发布 pending_error，不抢派发权。
    // 与 error callback 共用 fatal_reported.exchange，保证一次物理错误至多投递一次。
    bool dispatch_pending_error() noexcept
    {
        AudioError error = AudioError::None;
        bool claimed = false;
        std::shared_ptr<AudioStreamEventCallback> callback;
        {
            std::lock_guard lock(event_callback_mutex);
            error = pending_error.exchange(AudioError::None, std::memory_order_acq_rel);
            claimed = error != AudioError::None
                && !fatal_reported.exchange(true, std::memory_order_acq_rel);
            if (claimed) {
                error_dispatch_pending.store(true, std::memory_order_release);
            }
            callback = event_callback_;
        }
        if (!claimed) {
            return false;
        }
        dispatch_event(callback, AudioStreamEvent { error, generation });
        error_dispatch_pending.store(false, std::memory_order_release);
        return true;
    }

    void report_fatal_once(AudioError error) noexcept
    {
        // error callback（非 RT）：与 retire/stop 串行化，但锁外派发事件。
        bool claimed = false;
        std::shared_ptr<AudioStreamEventCallback> callback;
        {
            std::lock_guard lock(event_callback_mutex);
            if (error == AudioError::None
                || !active.load(std::memory_order_acquire)) {
                stale_events_dropped.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            pending_error.store(error, std::memory_order_release);
            running.store(false, std::memory_order_release);
            claimed = !fatal_reported.exchange(true, std::memory_order_acq_rel);
            if (claimed) {
                error_dispatch_pending.store(true, std::memory_order_release);
            }
            callback = event_callback_;
        }
        if (claimed) {
            dispatch_event(callback, AudioStreamEvent { error, generation });
            error_dispatch_pending.store(false, std::memory_order_release);
        }
    }

private:
    void dispatch_event(const std::shared_ptr<AudioStreamEventCallback>& callback,
        const AudioStreamEvent& event) noexcept
    {
        // claim 时已在锁内拷贝回调引用；stop 随后清成员不会丢掉已认领的事件。
        if (!callback) {
            return;
        }
        try {
            (*callback)(event);
        } catch (...) {
            // 事件回调自身承诺 noexcept；这里兜住实现违约，避免逃逸到 AAudio。
        }
    }

    std::mutex event_callback_mutex;
    std::shared_ptr<AudioStreamEventCallback> event_callback_;
};

struct ErrorCallbackKey {
    AAudioStream* stream;
    StreamGeneration generation;

    bool operator<(const ErrorCallbackKey& other) const noexcept
    {
        if (stream != other.stream) {
            return std::less<AAudioStream*> { }(stream, other.stream);
        }
        return generation < other.generation;
    }
};

// stream 指针可能因 close/open 复用，所以 key 必须同时包含 generation。
// 注册表只被控制线程与 error callback 线程访问，绝不在 RT data callback 上使用。
class ErrorCallbackRegistry {
public:
    void add(AAudioStream* stream, const std::shared_ptr<StreamState>& state)
    {
        std::lock_guard lock(mutex_);
        states_.insert_or_assign(ErrorCallbackKey { stream, state->generation }, state);
    }

    void remove(AAudioStream* stream, StreamGeneration generation) noexcept
    {
        std::lock_guard lock(mutex_);
        states_.erase(ErrorCallbackKey { stream, generation });
    }

    [[nodiscard]] std::shared_ptr<StreamState> find(
        AAudioStream* stream, StreamGeneration generation) const
    {
        std::lock_guard lock(mutex_);
        const auto it = states_.find(ErrorCallbackKey { stream, generation });
        return it == states_.end() ? nullptr : it->second;
    }

private:
    mutable std::mutex mutex_;
    std::map<ErrorCallbackKey, std::shared_ptr<StreamState>> states_;
};

inline ErrorCallbackRegistry& error_callback_registry() noexcept
{
    // 进程生命周期的注册表避免静态析构顺序与仍未退出的 AAudio 回调竞争。
    // 每条流在 stop/abandon 时移除，不存在随流数量增长的留存。
    static auto* const registry = new ErrorCallbackRegistry;
    return *registry;
}

} // namespace aqua::audio::aaudio::detail

#endif // AQUA_AUDIO_PLAYBACK_AAUDIO_AAUDIO_STREAM_STATE_H
