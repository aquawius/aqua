// Aqua client C API 实现：ClientRuntime 的薄 wrapper + 监督线程。
// 业务、生命周期、音频路径全部在 aqua::runtime::ClientRuntime；
// 本文件只负责 C 边界转换与 CLI control timer 语义的线程化。

#include "aqua/c_api/aqua_capi.h"
// 与 aqua_capi.cpp 同目录的私有头（quoted include 先搜本文件目录）。
#include "aqua_capi_config.h"
#include "aqua_capi_internal.h"

#include "aqua/logger/logger.h"
#include "aqua/runtime/client_runtime.h"
#include "aqua/version.h"

#include <asio.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// ---- 枚举镜像数值与 core C++ 枚举强一致（编译期契约，全值锁定）----
#define AQUA_CAPI_ASSERT_ENUM_MIRROR(cpp_enum, c_value) \
    static_assert(static_cast<int>(cpp_enum) == c_value, #cpp_enum " != " #c_value)

AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::runtime::RuntimeState::Created, AQUA_STATE_CREATED);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::runtime::RuntimeState::Starting, AQUA_STATE_STARTING);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::runtime::RuntimeState::Running, AQUA_STATE_RUNNING);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::runtime::RuntimeState::Degraded, AQUA_STATE_DEGRADED);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::runtime::RuntimeState::Stopping, AQUA_STATE_STOPPING);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::runtime::RuntimeState::Stopped, AQUA_STATE_STOPPED);

AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::PlaybackState::Inactive, AQUA_PLAYBACK_INACTIVE);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::PlaybackState::Starting, AQUA_PLAYBACK_STARTING);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::PlaybackState::Running, AQUA_PLAYBACK_RUNNING);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::PlaybackState::Switching, AQUA_PLAYBACK_SWITCHING);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::PlaybackState::Fatal, AQUA_PLAYBACK_FATAL);

AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::RouteIntentOwner::None, AQUA_ROUTE_FOLLOW_SYSTEM);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::RouteIntentOwner::Application, AQUA_ROUTE_PREFER_CURRENT);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::RouteIntentOwner::User, AQUA_ROUTE_PREFERRED_DEVICE);

AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::SwitchOutcome::None, AQUA_SWITCH_NONE);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::SwitchOutcome::Switched, AQUA_SWITCH_SWITCHED);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::SwitchOutcome::RolledBack, AQUA_SWITCH_ROLLED_BACK);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::SwitchOutcome::FellBackToSystem, AQUA_SWITCH_FELL_BACK_TO_SYSTEM);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::SwitchOutcome::Fatal, AQUA_SWITCH_FATAL);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::SwitchOutcome::RetryPending, AQUA_SWITCH_RETRY_PENDING);

AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::None, AQUA_AUDIO_NONE);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::DeviceNotFound, AQUA_AUDIO_DEVICE_NOT_FOUND);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::DeviceUnavailable, AQUA_AUDIO_DEVICE_UNAVAILABLE);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::DeviceDisconnected, AQUA_AUDIO_DEVICE_DISCONNECTED);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::FormatUnsupported, AQUA_AUDIO_FORMAT_UNSUPPORTED);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::NotSupported, AQUA_AUDIO_NOT_SUPPORTED);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::PermissionDenied, AQUA_AUDIO_PERMISSION_DENIED);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::AlreadyRunning, AQUA_AUDIO_ALREADY_RUNNING);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::NotRunning, AQUA_AUDIO_NOT_RUNNING);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::InvalidArgument, AQUA_AUDIO_INVALID_ARGUMENT);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::AudioError::BackendFailed, AQUA_AUDIO_BACKEND_FAILED);

AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::LogLevel::Trace, AQUA_LOG_TRACE);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::LogLevel::Debug, AQUA_LOG_DEBUG);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::LogLevel::Info, AQUA_LOG_INFO);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::LogLevel::Warn, AQUA_LOG_WARN);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::LogLevel::Error, AQUA_LOG_ERROR);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::LogLevel::Fatal, AQUA_LOG_FATAL);

AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::MediaCodecKind::Pcm, AQUA_CODEC_PCM);
AQUA_CAPI_ASSERT_ENUM_MIRROR(aqua::audio::MediaCodecKind::Opus, AQUA_CODEC_OPUS);

#undef AQUA_CAPI_ASSERT_ENUM_MIRROR

namespace {

// core 日志只初始化一次：init_logger() 非幂等（每次替换 spdlog 默认 logger），
// C API 允许多次 create/destroy，必须以 call_once 守护。
std::once_flag g_logger_once;

aqua::LogLevel capi_log_level(int32_t level)
{
    switch (level) {
    case AQUA_LOG_TRACE:
        return aqua::LogLevel::Trace;
    case AQUA_LOG_DEBUG:
        return aqua::LogLevel::Debug;
    case AQUA_LOG_INFO:
        return aqua::LogLevel::Info;
    case AQUA_LOG_WARN:
        return aqua::LogLevel::Warn;
    case AQUA_LOG_ERROR:
        return aqua::LogLevel::Error;
    case AQUA_LOG_FATAL:
        return aqua::LogLevel::Fatal;
    default:
        return aqua::LogLevel::Info;
    }
}

// 帧 -> 毫秒（采样率未知时 0）。诊断的 ms 口径只在这里换算一次。
double frames_to_ms(std::uint32_t frames, std::uint32_t sample_rate) noexcept
{
    if (sample_rate == 0) {
        return 0.0;
    }
    return static_cast<double>(frames) * 1000.0 / static_cast<double>(sample_rate);
}

double slots_to_ms(std::uint32_t slots, double packet_ms) noexcept
{
    return static_cast<double>(slots) * packet_ms;
}

} // namespace

// 进程级日志级别，立即生效。定义必须在匿名 namespace **外**：头文件以 extern "C"
// 声明，匿名 namespace 内定义会变成内部链接 + C++ 改名，Android JNI 按 C 符号
// 链接时 undefined（Windows 无调用点不会暴露）。
void aqua_set_log_level(int level) noexcept
{
    // 与 config 里的 log_level 同一条映射（capi_log_level）。
    aqua::set_log_level(capi_log_level(level));
}

// ---- C API handle：core 对象 + IO/监督线程 ----

inline constexpr std::uint32_t kClientMagic = 0x4171'434Cu; // "AqCL"

struct aqua_client {
    std::uint32_t magic = kClientMagic;
    asio::io_context ioc;
    aqua::runtime::ClientRuntimeConfig config;
    std::unique_ptr<aqua::runtime::ClientRuntime> runtime;
    // start 失败原因：由调用 start 的控制线程写，但**可以被任意线程读**——
    // nativeGetLastError / aqua_client_get_last_error 是 App 失败后刷新 UI 的
    // 自然调用点，JNI 从主线程轮询完全没有约束。std::string 的赋值可能重新分配，
    // 与并发读构成 UB，所以读写都走 diagnostics_cache_mutex（只在失败路径与
    // 查询路径取锁，不在热路径），并对外只暴露拷贝。
    std::string start_error;
    // 五个 JNI 分组是五次独立调用；缓存同一拍快照，避免 age 窗口被第一组
    // 消费后其余组读到 0（ledger 的 store/decode 会因此永远为 0）。
    mutable std::mutex diagnostics_cache_mutex;
    mutable std::optional<aqua::diagnostics::ClientDiagnosticsSnapshot> diagnostics_cache;
    mutable std::chrono::steady_clock::time_point diagnostics_cache_at { };
    // 线程声明顺序 = 析构逆序 join：control_thread / io_thread 都先于 runtime
    // 析构（控制线程的 poll_control / 唤醒等待不会触碰已销毁对象）。
    std::jthread io_thread;
    std::jthread control_thread;

    explicit aqua_client(aqua::runtime::ClientRuntimeConfig cfg)
        : config(std::move(cfg))
    {
    }

    void set_start_error(std::string text) noexcept
    {
        try {
            std::lock_guard lock(diagnostics_cache_mutex);
            start_error = std::move(text);
        } catch (...) {
            // 锁不可用（理论上不可达）：放弃写入，失败原因仍留在运行日志里。
        }
    }

    [[nodiscard]] std::string start_error_snapshot() const noexcept
    {
        try {
            std::lock_guard lock(diagnostics_cache_mutex);
            return start_error;
        } catch (...) {
            return { };
        }
    }

    void io_main()
    {
        ioc.run();
    }

    // CLI control jthread 的等价物（client_main.cpp 同构）：500ms 监督 tick +
    // 设备事件 condvar 即时唤醒。Degraded / Fatal 都是终态：停 runtime + ioc。
    void control_main(std::stop_token st)
    {
        const auto period = aqua::runtime::RUNTIME_CONTROL_POLL_INTERVAL;
        const auto poll_once = [this]() -> bool {
            const auto verdict = runtime->poll_control();
            if (verdict != aqua::runtime::ClientRuntime::ControlPoll::Continue) {
                const auto snapshot = runtime->take_diagnostics_snapshot();
                aqua::log_debug_fmt("event=capi.supervision_terminal state={} heartbeat_failed={} playback_state={}",
                    aqua::runtime::runtime_state_name(snapshot.state), snapshot.net.heartbeat_failed,
                    aqua::audio::playback_state_name(snapshot.playback_state));
                runtime->stop();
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
            const bool event = runtime->wait_control_wake(shard);
            if (st.stop_requested()) {
                return;
            }
            if (std::chrono::steady_clock::now() >= next) {
                next = std::chrono::steady_clock::now() + period;
                if (!poll_once()) {
                    return;
                }
            } else if (event) {
                // 事件即时路径：不重置周期锚点，500ms tick 节奏不变。
                if (!poll_once()) {
                    return;
                }
            }
        }
    }

    // start 的所有失败出口（含 C++ 异常与线程创建失败）共用同一条收尾路径。
    // noexcept：C 边界不能再次抛出；每一步都尽力执行，单个 join 失败不跳过另一个。
    void unwind_failed_start(std::string_view fallback_error) noexcept
    {
        if (start_error_snapshot().empty() && !fallback_error.empty()) {
            try {
                set_start_error(std::string(fallback_error));
            } catch (...) {
                // OOM 时仍继续回收线程；last_error 可能为空，但不得因此泄漏线程。
            }
        }
        try {
            runtime->stop();
        } catch (...) {
            // Core stop 自身抛出时仍继续停止 io 并回收 wrapper 创建的线程。
        }
        if (io_thread.joinable()) {
            (void)runtime->drain_receive_strand(std::chrono::milliseconds { 500 });
        } else {
            // start 在 IO 线程创建前失败时没有后台 run() 排空 posted close；
            // 在控制线程上有界执行，避免失败句柄残留 UDP socket 到 destroy。
            try {
                ioc.restart();
                ioc.run_for(std::chrono::milliseconds { 100 });
            } catch (...) {
            }
        }
        ioc.stop();
        control_thread.request_stop();
        io_thread.request_stop();
        try {
            if (control_thread.joinable()) {
                control_thread.join();
            }
        } catch (...) {
        }
        try {
            if (io_thread.joinable()) {
                io_thread.join();
            }
        } catch (...) {
        }
    }
};

// ---- 版本 / 枚举名 ----

const char* aqua_version(void) noexcept
{
    return AQUA_CORE_VERSION;
}

const char* aqua_git_hash(void) noexcept
{
    return AQUA_CORE_GIT_HASH;
}

uint32_t aqua_client_abi_version(void) noexcept
{
    return AQUA_CAPI_ABI_VERSION;
}

const char* aqua_runtime_state_name(int state) noexcept
{
    return aqua::runtime::runtime_state_name(
        static_cast<aqua::runtime::RuntimeState>(state));
}

const char* aqua_audio_error_name(int error) noexcept
{
    return aqua::audio::audio_error_name(static_cast<aqua::audio::AudioError>(error));
}

// ---- 生命周期 ----

aqua_client_t* aqua_client_create(const aqua_client_config_t* config) noexcept
{
    // 配置装配与日志初始化都放在 try 之内：init_logger() 会构造 spdlog sink，
    // build 会分配字符串，二者都可能抛；异常越过 extern "C" 边界会 terminate。
    try {
        const auto check = aqua::capi::detail::check_config(config);
        if (check != aqua::capi::detail::ConfigCheck::Ok) {
            // 日志尚未初始化时 log_* 是 no-op，这里直接返回即可。
            std::call_once(g_logger_once, [] {
                aqua::init_logger();
                aqua::set_log_level(aqua::default_log_level());
            });
            aqua::log_error_fmt("event=capi.config_rejected reason={} struct_size={}",
                aqua::capi::detail::config_check_name(check),
                config != nullptr ? config->struct_size : 0U);
            return nullptr;
        }
        std::call_once(g_logger_once, [] {
            aqua::init_logger();
            aqua::set_log_level(aqua::default_log_level());
        });
        if (config->log_level >= 0) {
            aqua::set_log_level(capi_log_level(config->log_level));
        }
        auto cfg = aqua::capi::detail::build_runtime_config(*config);
        std::unique_ptr<aqua_client_t> client = std::make_unique<aqua_client_t>(std::move(cfg));
        client->runtime = std::make_unique<aqua::runtime::ClientRuntime>(client->ioc, client->config);
        aqua::log_debug_fmt("event=capi.handle_created server={} codec={} capacity_ms={:g}",
            client->config.server_ip, static_cast<int>(config->request_codec),
            client->config.playout_capacity_ms);
        return client.release();
    } catch (...) {
        return nullptr;
    }
}

int aqua_client_start(aqua_client_t* client) noexcept
{
    try {
        if (!aqua_client_handle_valid(client) || client->runtime == nullptr) {
            return AQUA_ERR_INVALID_ARGUMENT;
        }
        if (client->runtime->state() == aqua::runtime::RuntimeState::Stopped) {
            aqua::log_error("event=capi.start_rejected reason=runtime_stopped");
            return AQUA_ERR_START_FAILED;
        }
        if (client->io_thread.joinable() || client->control_thread.joinable()) {
            aqua::log_error("event=capi.start_rejected reason=supervision_thread_running");
            return AQUA_ERR_INVALID_ARGUMENT;
        }

        // 失败原因在 start 返回后要给 App 一个可读串。这里只调用 Core 已有的
        // 校验函数（不复制规则）；音频/后端类失败没有结构化原因，留给日志。
        {
            std::lock_guard lock(client->diagnostics_cache_mutex);
            client->diagnostics_cache.reset();
        }
        client->set_start_error({ });
        std::optional<std::string> validation_error
            = aqua::runtime::validate_client_endpoint(client->config);
        if (!validation_error) {
            validation_error = aqua::runtime::validate_client_identity(client->config);
        }
        if (!validation_error) {
            validation_error = aqua::runtime::validate_client_playout_config(client->config);
        }
        if (validation_error) {
            client->set_start_error(*validation_error);
            aqua::log_error_fmt("event=capi.config_rejected reason=validation err=\"{}\"",
                aqua::log_quote(*validation_error));
            // 与 runtime 内部失败路径一致：失败的句柄落到 Stopped，只能 destroy 重建。
            client->unwind_failed_start(std::string_view { });
            return AQUA_ERR_START_FAILED;
        }

        if (!client->runtime->start()) {
            // runtime 已把配置、控制面、握手或播放管线失败的原因写成可读文本；
            // C API 原样带回，JNI/App 不再只能看到“start failed”。
            client->set_start_error(client->runtime->last_start_error());
            aqua::log_debug("event=capi.start_failed reason=runtime_start");
            client->unwind_failed_start("runtime start failed");
            return AQUA_ERR_START_FAILED;
        }

        try {
            client->io_thread = std::jthread([client](std::stop_token st) {
                // stop 请求 → ioc.stop()：io_main 阻塞在 ioc.run()，不打断则
                // jthread 析构的 auto-join 会挂死。
                std::stop_callback cb(st, [client] { client->ioc.stop(); });
                client->io_main();
            });
        } catch (...) {
            client->unwind_failed_start("failed to create io thread");
            return AQUA_ERR_START_FAILED;
        }
        try {
            client->control_thread = std::jthread([client](std::stop_token st) {
                client->control_main(st);
            });
        } catch (...) {
            client->unwind_failed_start("failed to create control thread");
            return AQUA_ERR_START_FAILED;
        }
        return AQUA_OK;
    } catch (...) {
        // 配置字符串、校验、runtime start 或日志中的任何异常均不得越过 C 边界。
        // 必须在返回前尽力恢复 Stopped，并回收已经创建的 io/control 线程。
        client->unwind_failed_start("client start failed: C++ exception");
        aqua::log_error("event=capi.start_failed reason=exception");
        return AQUA_ERR_START_FAILED;
    }
}

int aqua_client_stop(aqua_client_t* client) noexcept
{
    if (!aqua_client_handle_valid(client)) {
        return AQUA_ERR_INVALID_ARGUMENT;
    }
    try {
        client->runtime->stop();
        {
            std::lock_guard lock(client->diagnostics_cache_mutex);
            client->diagnostics_cache.reset();
        }
        if (client->io_thread.joinable()) {
            (void)client->runtime->drain_receive_strand(std::chrono::milliseconds { 500 });
        } else {
            try {
                client->ioc.restart();
                client->ioc.run_for(std::chrono::milliseconds { 100 });
            } catch (...) {
            }
        }
        client->ioc.stop();
        // 先收控制线程再收网络线程：控制线程可能正阻塞在一次设备事务里
        // （runtime->stop 已与其 lifecycle_mutex_ 串行），分片等待保证
        // request_stop 至多晚 50ms 被观察到。
        client->control_thread.request_stop();
        if (client->control_thread.joinable()) {
            client->control_thread.join();
        }
        client->io_thread.request_stop();
        if (client->io_thread.joinable()) {
            client->io_thread.join();
        }
        return AQUA_OK;
    } catch (...) {
        aqua::log_error("event=capi.stop_failed reason=exception");
        return AQUA_ERR_INTERNAL;
    }
}

bool aqua_client_handle_valid(const aqua_client_t* client) noexcept
{
    return client != nullptr && client->magic == kClientMagic;
}

void aqua_client_destroy(aqua_client_t* client) noexcept
{
    if (!aqua_client_handle_valid(client)) {
        aqua::log_error("event=capi.destroy_rejected reason=invalid_handle");
        return;
    }
    (void)aqua_client_stop(client);
    client->magic = 0;
    delete client;
    aqua::log_debug("event=capi.handle_destroyed");
}

// ---- 查询 ----

int aqua_client_get_state(const aqua_client_t* client) noexcept
{
    if (!aqua_client_handle_valid(client) || client->runtime == nullptr) {
        return -1;
    }
    return static_cast<int>(client->runtime->state());
}

int aqua_client_get_last_audio_error(const aqua_client_t* client) noexcept
{
    if (!aqua_client_handle_valid(client) || client->runtime == nullptr) {
        return -1;
    }
    return static_cast<int>(client->runtime->last_audio_error());
}

uint64_t aqua_client_get_audio_error_epoch(const aqua_client_t* client) noexcept
{
    if (!aqua_client_handle_valid(client) || client->runtime == nullptr) {
        return 0;
    }
    return client->runtime->audio_error_epoch();
}

int aqua_client_get_last_error(const aqua_client_t* client, char* out, int out_size) noexcept
{
    if (!aqua_client_handle_valid(client) || out == nullptr || out_size <= 0) {
        return -1;
    }
    // 先在锁内拿一份拷贝：这个函数是 public 查询 API，JNI 会在任意线程轮询，
    // 直接对 start_error 取 string_view 会与 start 线程的赋值竞争。
    const std::string start_error = client->start_error_snapshot();
    std::string_view text = start_error;
    if (text.empty() && client->runtime != nullptr) {
        text = client->runtime->last_terminal_error();
    }
    if (text.empty()) {
        out[0] = '\0';
        return 0;
    }
    const auto n = static_cast<int>(text.size());
    if (n >= out_size) {
        // 缓冲区不足：截断，返回所需大小（不含 '\0'），调用方可据此重新分配。
        std::memcpy(out, text.data(), static_cast<std::size_t>(out_size - 1));
        out[out_size - 1] = '\0';
        return n;
    }
    std::memcpy(out, text.data(), static_cast<std::size_t>(n));
    out[n] = '\0';
    return n;
}

// ---- 模块化诊断 ----

namespace {

template <typename Fn>
int with_snapshot(const aqua_client_t* client, Fn&& fill)
{
    if (!aqua_client_handle_valid(client) || client->runtime == nullptr) {
        return AQUA_ERR_INVALID_ARGUMENT;
    }
    // JNI 的五个分组是五次独立调用。若每次都重新 take，第一组会消费 age 窗口，
    // 后面的 ledger 只能读到 0。这里缓存同一拍（UI 一次刷新内）快照。
    constexpr auto kCacheTtl = std::chrono::milliseconds { 250 };
    const auto now = std::chrono::steady_clock::now();
    // take + store 必须与 stop() 的 cache reset 同锁：否则 stop 清空后，一个
    // 早已开始的旧快照仍可能重新填回 cache，让已停止会话的诊断“复活”。
    std::lock_guard lock(client->diagnostics_cache_mutex);
    if (client->diagnostics_cache.has_value()
        && now - client->diagnostics_cache_at < kCacheTtl) {
        fill(*client->diagnostics_cache);
        return AQUA_OK;
    }
    auto snapshot = client->runtime->take_diagnostics_snapshot();
    client->diagnostics_cache = snapshot;
    client->diagnostics_cache_at = std::chrono::steady_clock::now();
    fill(snapshot);
    return AQUA_OK;
}

} // namespace

int aqua_client_get_state_snapshot(const aqua_client_t* client, aqua_state_snapshot_t* out) noexcept
{
    try {
        if (out == nullptr) {
            return AQUA_ERR_INVALID_ARGUMENT;
        }
        return with_snapshot(client, [&](const auto& s) {
            *out = aqua_state_snapshot_t { };
            out->field_count = AQUA_STATE_FIELD_COUNT;
            out->state = static_cast<int32_t>(s.state);
            out->playback_state = static_cast<int32_t>(s.playback_state);
            out->route_mode = static_cast<int32_t>(s.route_mode);
            out->switch_outcome = static_cast<int32_t>(s.switch_result.outcome);
            out->switch_error = static_cast<int32_t>(s.switch_result.last_error);
            out->switch_duration_ms = s.switch_result.duration_ms;
            out->switch_seq = s.switch_seq;
            out->concealment = client->config.playout_concealment ? 1 : 0;
            out->splice = client->config.playout_splice_enabled ? 1 : 0;
            out->rate_control = client->runtime->rate_control_active() ? 1 : 0;
            std::snprintf(out->requested_device_id, sizeof(out->requested_device_id), "%s",
                s.requested_device_id.value().c_str());
            std::snprintf(out->stream_device_id, sizeof(out->stream_device_id), "%s",
                s.stream.device_id.value().c_str());
        });
    } catch (...) {
        return AQUA_ERR_INTERNAL;
    }
}

int aqua_client_get_stream_snapshot(const aqua_client_t* client, aqua_stream_snapshot_t* out) noexcept
{
    try {
        if (out == nullptr) {
            return AQUA_ERR_INVALID_ARGUMENT;
        }
        return with_snapshot(client, [&](const auto& s) {
            *out = aqua_stream_snapshot_t { };
            out->field_count = AQUA_STREAM_FIELD_COUNT;
            out->backend = static_cast<uint32_t>(s.stream.backend);
            out->sample_rate = s.stream.sample_rate;
            out->channels = s.stream.channels;
            out->performance_mode = s.stream.performance_mode;
            out->frames_per_burst = s.stream.frames_per_burst;
            out->buffer_capacity_frames = s.stream.buffer_capacity_frames;
            out->buffer_size_frames = s.stream.buffer_size_frames;
            out->output_buffering_frames = s.stream.output_buffering_frames;
            out->output_buffering_ms = frames_to_ms(s.stream.output_buffering_frames,
                s.stream.sample_rate);
            out->current_padding_frames = s.stream.current_padding_frames;
            out->endpoint_latency_ms = static_cast<double>(s.stream.endpoint_latency_ns) / 1.0e6;
            out->callback_count = s.stream.callback_count;
            out->xrun_count = s.stream.xrun_count;
            out->sample_rate_adjusted = s.playback_ex.sample_rate_adjusted ? 1 : 0;
            out->callback_frames = s.playback_ex.callback_frames;
            out->callback_cost_ns = s.playback_ex.callback_cost_ns;
            out->callback_cost_max_ns = s.playback_ex.callback_cost_max_ns;
            out->callback_overruns = s.playback_ex.callback_overruns;
            out->stale_events_dropped = s.playback_ex.stale_events_dropped;
            out->empty_event_skips = s.playback_ex.empty_event_skips;
            out->catchup_frames = s.playback_ex.catchup_frames;
            out->catchup_frames_max = s.playback_ex.catchup_frames_max;
            out->format_stage_overflows = s.playback.format_stage_overflows;
        });
    } catch (...) {
        return AQUA_ERR_INTERNAL;
    }
}

int aqua_client_get_net_snapshot(const aqua_client_t* client, aqua_net_snapshot_t* out) noexcept
{
    try {
        if (out == nullptr) {
            return AQUA_ERR_INVALID_ARGUMENT;
        }
        return with_snapshot(client, [&](const auto& s) {
            *out = aqua_net_snapshot_t { };
            out->field_count = AQUA_NET_FIELD_COUNT;
            out->rx_packets = s.net.transport.rx_packets;
            out->rx_bytes = s.net.transport.rx_bytes;
            out->rx_errors = s.net.transport.rx_errors;
            out->rx_unreachable = s.net.transport.rx_unreachable;
            out->tx_packets = s.net.transport.tx_packets;
            out->tx_bytes = s.net.transport.tx_bytes;
            out->tx_errors = s.net.transport.tx_errors;
            out->tx_dropped = s.net.transport.tx_dropped;
            out->tx_enqueue_failures = s.net.transport.tx_enqueue_failures;
            out->tx_queue_depth = s.net.transport.tx_queue_depth;
            out->audio_frames_accepted = s.net.audio_frames_accepted;
            out->rx_audio_gap_events = s.net.rx_audio_sequence_gap_events;
            out->rx_audio_missing_frames = s.net.rx_audio_sequence_missing_frames;
            out->malformed_datagrams = s.net.malformed_datagrams;
            out->unexpected_sender_datagrams = s.net.unexpected_sender_datagrams;
            out->wrong_session_acks = s.net.wrong_session_acks;
            out->audio_payload_mismatches = s.net.audio_payload_mismatches;
            out->non_audio_datagrams = s.net.non_audio_datagrams;
            out->heartbeat_ack_count = s.net.heartbeat_ack_count;
            out->heartbeat_ack_misses = s.net.heartbeat_ack_misses;
            out->heartbeat_ack_age_ms = s.net.heartbeat_ack_age_ms;
            out->heartbeat_failed = s.net.heartbeat_failed ? 1 : 0;
            out->heartbeat_handshake_send_attempts = s.net.heartbeat_handshake_send_attempts;
            out->estimator_jitter_ms = s.net.estimator_jitter_ms;
            out->estimator_base_delay_ms = s.net.estimator_base_delay_ms;
            out->estimator_transit_ms = s.net.estimator_transit_ms;
            out->estimator_base_set = s.net_ex.estimator_base_set ? 1 : 0;
            out->estimator_packets = s.net_ex.estimator_packets;
            out->estimator_missing_packets = s.net_ex.estimator_missing_packets;
            out->estimator_gap_events = s.net_ex.estimator_gap_events;
            out->estimator_reordered_packets = s.net.estimator_reordered_packets;
            out->estimator_duplicate_packets = s.net.estimator_duplicate_packets;
            out->estimator_late_packets = s.net.estimator_late_packets;
            out->rx_consecutive_errors = s.net_ex.rx_consecutive_errors;
            out->udp_family = s.net_ex.udp_family;
        });
    } catch (...) {
        return AQUA_ERR_INTERNAL;
    }
}

int aqua_client_get_playout_snapshot(const aqua_client_t* client,
    aqua_playout_snapshot_t* out) noexcept
{
    try {
        if (out == nullptr) {
            return AQUA_ERR_INVALID_ARGUMENT;
        }
        return with_snapshot(client, [&](const auto& s) {
            const auto& po = s.playout;
            const auto& pd = s.playout_decision;
            const double packet_ms = po.packet_ms;
            *out = aqua_playout_snapshot_t { };
            out->field_count = AQUA_PLAYOUT_FIELD_COUNT;
            out->capacity_ms = slots_to_ms(po.capacity_slots, packet_ms);
            out->packet_ms = packet_ms;
            out->target_ms = po.target_ms;
            out->fixed_target_ms = pd.fixed_target_ms;
            out->init_target_ms = po.init_target_ms;
            out->max_target_ms = slots_to_ms(po.max_target_slots, packet_ms);
            out->headroom_ms = slots_to_ms(po.target_headroom_slots, packet_ms);
            out->geometric_floor_ms = slots_to_ms(pd.geometric_floor_slots, packet_ms);
            out->drift_floor_ms = po.drift_floor_ms;
            out->lead_ms = po.lead_ms;
            out->lead_p50_ms = po.lead_p50_ms;
            out->lead_p99_ms = po.lead_p99_ms;
            out->water_level = po.target_ms > 0.0 ? po.lead_ms / po.target_ms : 0.0;
            out->start_lead_ms = po.start_lead_ms;
            out->start_skip_ms = po.start_skip_ms;
            out->target_changes = po.target_changes;
            out->target_generation = po.target_generation;
            out->adaptive = pd.adaptive ? 1 : 0;
            out->anchored = po.anchored ? 1 : 0;
            out->play_sequence = po.play_sequence;
            out->frontier = po.frontier;
            out->media_frontier = po.media_frontier;
            out->epoch = po.epoch;
            out->pull_calls = po.pull_calls;
            out->pull_frames = po.pull_frames;
            out->pull_silence_frames = po.pull_silence_frames;
            out->missing_slots = po.missing_slots;
            out->late = po.late;
            out->out_of_window = po.out_of_window;
            out->plc_slots = po.plc_slots;
            out->fill_slots = po.fill_slots;
            out->plc_fail_slots = po.plc_fail_slots;
            out->decode_fail_slots = po.decode_fail_slots;
            out->missing_ratio = po.underrun_ratio;
            out->fill_duty = po.fill_duty;
            out->reanchor_count = po.reanchor_count;
            out->forward_reanchors = po.forward_reanchors;
            out->stream_restart_reanchors = po.stream_restart_reanchors;
            out->reanchor_reason = po.last_reanchor_reason;
            out->drop_events = po.drop_events;
            out->drop_frames = po.drop_frames;
            out->resync_events = po.resync_events;
            out->conceal_source_slots = po.conceal_source_slots;
            out->conceal_loss_slots = po.conceal_loss_slots;
            out->stall_events = pd.stall_events;
            out->stall_peak_ms = pd.stall_peak_ms;
            out->last_stall_gap_ms = pd.last_stall_gap_ms;
            out->arrival_interval_ms = pd.arrival_interval_ms;
            out->tail_p99_ms = pd.tail_p99_ms;
            out->tail_samples = pd.tail_samples;
            out->lead_over_double_target = po.lead_over_double_target;
            out->playout_age_ms = po.playout_age_ms;
            out->playout_age_p99_ms = po.playout_age_p99_ms;
            out->e2e_ms = po.e2e_ms;
            out->decode_mean_us = po.decode_mean_us;
            out->decode_p99_us = po.decode_p99_us;
            out->rate_ratio = po.rate_ratio;
            out->bl_ewma_ms = po.bl_ewma_ms;
            out->drift_ppm = po.drift_ppm;
            out->drift_valid = po.drift_valid ? 1 : 0;
            out->playout_state = po.playout_state;
            out->arrival_ahead_ms = static_cast<double>(po.arrival_ahead_slots) * packet_ms;
            out->consecutive_oow = po.consecutive_oow;
            out->last_drop_reason = po.last_drop_reason;
        });
    } catch (...) {
        return AQUA_ERR_INTERNAL;
    }
}

int aqua_client_get_ledger_snapshot(const aqua_client_t* client, aqua_ledger_snapshot_t* out) noexcept
{
    try {
        if (out == nullptr) {
            return AQUA_ERR_INVALID_ARGUMENT;
        }
        return with_snapshot(client, [&](const auto& s) {
            const auto stage_ms = [&s](const char* name) {
                const auto* stage = s.ledger.find(name);
                return (stage != nullptr && stage->known) ? stage->ms : 0.0;
            };
            *out = aqua_ledger_snapshot_t { };
            out->field_count = AQUA_LEDGER_FIELD_COUNT;
            out->total_ms = s.ledger.total_ms();
            out->sum_ms = s.ledger.sum_ms();
            out->unaccounted_ms = s.ledger.unaccounted_ms();
            out->decode_ms = stage_ms("dec");
            out->store_ms = stage_ms("store");
            out->endpoint_ms = stage_ms("ep");
        });
    } catch (...) {
        return AQUA_ERR_INTERNAL;
    }
}

// ---- 连接结果 ----

int aqua_client_get_connect_result(const aqua_client_t* client,
    aqua_connect_result_t* out) noexcept
{
    try {
        if (!aqua_client_handle_valid(client) || client->runtime == nullptr || out == nullptr) {
            return AQUA_ERR_INVALID_ARGUMENT;
        }
        const auto cr = client->runtime->connect_result();
        if (!cr.is_valid()) {
            return AQUA_ERR_NOT_CONNECTED;
        }
        *out = aqua_connect_result_t { };
        out->session_id = cr.session_id;
        std::snprintf(out->advertised_udp_address, sizeof(out->advertised_udp_address), "%s",
            cr.udp_address.c_str());
        out->advertised_udp_port = cr.udp_port;
        out->audio_encoding = static_cast<std::int32_t>(cr.audio_format.encoding);
        out->channels = cr.audio_format.channels;
        out->sample_rate = cr.audio_format.sample_rate;
        out->frame_count = cr.frame_count;
        out->codec = static_cast<std::int32_t>(cr.codec);
        out->stream_id = cr.stream_id;
        out->ssrc = cr.ssrc;
        out->packet_ms = cr.audio_format.sample_rate > 0
            ? static_cast<double>(cr.frame_count) * 1000.0
                / static_cast<double>(cr.audio_format.sample_rate)
            : 0.0;
        out->opus_bitrate_kbps = cr.opus_bitrate_kbps;
        const auto learned = client->runtime->learned_peer_endpoint();
        if (learned) {
            std::snprintf(out->learned_udp_address, sizeof(out->learned_udp_address),
                "%s", learned->address().to_string().c_str());
            out->learned_udp_port = learned->port();
        }
        return AQUA_OK;
    } catch (...) {
        aqua::log_error("event=capi.get_connect_result_failed reason=exception");
        return AQUA_ERR_INTERNAL;
    }
}

// ---- 播放设备 ----

int aqua_client_set_playback_device(aqua_client_t* client, const char* device_id) noexcept
{
    try {
        if (!aqua_client_handle_valid(client) || client->runtime == nullptr) {
            return AQUA_ERR_INVALID_ARGUMENT;
        }
        std::optional<aqua::audio::AudioDeviceId> target;
        if (device_id != nullptr && device_id[0] != '\0') {
            target = aqua::audio::AudioDeviceId(device_id);
        }
        aqua::log_info_fmt("event=capi.set_playback_device device=\"{}\"",
            aqua::log_quote(target ? target->value() : std::string("follow_system")));
        const auto result = client->runtime->set_playback_device(std::move(target));
        if (!result.has_value()) {
            if (result.error() == aqua::audio::AudioError::NotRunning) {
                return AQUA_ERR_NOT_CONNECTED;
            }
            if (result.error() == aqua::audio::AudioError::InvalidArgument) {
                return AQUA_ERR_INVALID_ARGUMENT;
            }
            return AQUA_ERR_SWITCH_FAILED;
        }
        if (result->outcome == aqua::audio::SwitchOutcome::RetryPending) {
            // 回滚重试已挂起，事务仍是 Switching；不能投影成 AQUA_OK。
            return AQUA_ERR_SWITCH_PENDING;
        }
        return AQUA_OK;
    } catch (...) {
        aqua::log_error("event=capi.set_playback_device_failed reason=exception");
        return AQUA_ERR_INTERNAL;
    }
}

void aqua_client_notify_devices_changed(aqua_client_t* client,
    const char* const* present_ids, int32_t count) noexcept
{
    if (!aqua_client_handle_valid(client) || client->runtime == nullptr) {
        return;
    }
    try {
        // count 来自不可信调用方：钳制后转换，快照语义幂等可丢，非法直接丢弃。
        if (count < 0 || count > 4096) {
            return;
        }
        std::vector<aqua::audio::AudioDeviceId> ids;
        if (present_ids != nullptr && count > 0) {
            ids.reserve(static_cast<std::size_t>(count));
            for (int32_t i = 0; i < count; ++i) {
                if (present_ids[i] != nullptr && present_ids[i][0] != '\0') {
                    ids.emplace_back(present_ids[i]);
                }
            }
        }
        client->runtime->notify_devices_changed(std::move(ids));
    } catch (...) {
        // 异常不得越过 C 边界（Android 整进程崩）：丢弃本批快照即可。
    }
}
