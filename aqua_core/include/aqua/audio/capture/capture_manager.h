#ifndef AQUA_AUDIO_CAPTURE_CAPTURE_MANAGER_H
#define AQUA_AUDIO_CAPTURE_CAPTURE_MANAGER_H

// CaptureManager：采集生命周期的管理边界（doc/devices_and_switching.md §5.3）。
//
// 层级：ServerRuntime --> CaptureManager --> AudioCapture --> WASAPI
//
// 职责边界（对称 client PlaybackManager，防止切换策略下沉到 backend）：
//   - CaptureManager：持有 RoutePolicy、active device、switching 状态、
//     stop/start 顺序、候选链回滚、重试预算、诊断；
//   - AudioCapture：按 AudioRoute 打开一条流、callback 生命周期、backend
//     error 转换，并给每个事件打上 stream generation。
// AudioCapture 不提供 switch_device 之类的策略 API；restart 事务全部在
// CaptureManager 内编排为 stop -> start 序列。
//
// restart 事务链（doc/devices_and_switching.md §5.3）：
//   Switching -> 捕获 previous_active_device -> stop 旧流（同步 join 音频
//   线程，AudioCapture::stop 契约保证返回后旧回调不再访问 packetizer）
//   -> 依次尝试去重候选 [target, previous, system_default]
//   -> 首个成功者 Running；链耗尽 -> Fatal（终态，决策者可据此终止会话）。
//   全程不触碰 packetizer / network / session——seq 与时间线归它们所有，
//   capture 生命周期 ≠ 流时间线（§8 时间线不变式）。
//
// 格式不可变（共享原则）：首流成功后会话格式钉进 active_config（显式
// format），后续候选 start 必须原生支持该格式（encoding + channels 严格
// 相等；WASAPI 由 IsFormatSupported/Initialize 拒绝），否则该候选按
// FormatUnsupported 处理并尝试下一候选。
//
// 路由模型（§4，两根轴见 devices/audio_route.h 与 devices/route_policy.h）：
//   AudioRoute  = 给 backend 的请求：跟随系统 / 绑定到具体端点；
//   RoutePolicy = 本类的决策状态。server 侧 on_loss 恒为 Fatal
//                 （kLossAction）：钉住的采集源不可用即 stop，绝不降级到
//                 系统默认——静默换源会让采集内容与用户预期不符且无从告知。
//                 这与 client playback 的「永不主动静音」相反，差别由
//                 RouteLossAction 显式表达，不再靠两个同名不同义的枚举隐含。
//   归属只有 None / User 两种（无 Application）：server 无 UI，没有「保持
//   当前实际设备」的用户语义。运行期无手动切换入口，sticky = CLI 配置值。
//   source 方向运行期不可改。
//
// 不引入 playback 侧的路由稳定（settle）预算：那是 Android AudioPolicy 异步
// 重路由的特有现象（新流刚起来就被平台断开），而 Android 采集尚未实现；
// WASAPI 的设备失效不存在这个窗口。为未实现的平台预留机制只是负担。
//
// 防抖（§5）：所有自动 restart（错误驱动 + 默认变化驱动）共享同一个
// 10s 窗口最多 3 次的预算，超限按链耗尽处理（Fatal）。server 无手动切换，
// 无窗口重置来源。
//
// 线程约定：start/restart_on_error/tick/stop 必须由同一控制线程串行调用
// （ServerRuntime 生命周期路径，经 lifecycle_mutex_ 串行化）；查询
// （state/intent_owner/active_device/last_switch_result/stats）任意线程。
// block/event 回调运行在 backend 线程，禁止在回调内调用本类任何方法。

#include "aqua/audio/audio_stream_event.h"
#include "aqua/audio/audio_switch_result.h"
#include "aqua/audio/capture/audio_capture.h"
#include "aqua/audio/capture/audio_capture_config.h"
#include "aqua/audio/capture/capture_state.h"
#include "aqua/audio/devices/audio_device.h"
#include "aqua/audio/devices/device_set_poller.h"
#include "aqua/audio/devices/route_policy.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace aqua::audio {

// CaptureSwitchState 已移至独立头文件（capture_state.h），与 playback 侧
// （playback_state.h）对称拆分。两侧的路由词汇统一收敛到
// devices/route_policy.h：原 capture_route_mode.h / playback_route_mode.h
// 已删除，它们把「意图归属」与「丢失动作」压扁成一个值，导致同名的
// PreferredDevice 在两端语义相反（server=钉住即 Fatal，client=优先+降级）。

class AudioDeviceManager;

class CaptureManager final {
public:
    // server 侧丢失动作：钉住的采集源不可用即 Fatal，绝不静默换源。
    static constexpr RouteLossAction kLossAction = RouteLossAction::Fatal;

    // 创建平台采集后端；平台不支持时 available() == false。
    explicit CaptureManager(AudioDeviceManager& device_manager);

    // 直接注入后端实例（测试用）。device_manager 可为 nullptr：
    // 此时跳过候选解析（active_device 直接取请求值）且 tick() 不动作。
    explicit CaptureManager(std::unique_ptr<AudioCapture> capture,
        AudioDeviceManager* device_manager = nullptr);

    CaptureManager(const CaptureManager&) = delete;
    CaptureManager& operator=(const CaptureManager&) = delete;

    // 启动采集：转发 AudioCapture::start，并维护 CaptureSwitchState
    // （Starting -> Running；失败回 Inactive）。
    // 成功后记住 config 与回调（restart 复用）；回调经 shared bundle 保活
    // （AudioCaptureCallback 不可拷贝，restart 需要重新传入同一回调）。
    // 会话格式在首流成功后钉进 active_config（info() 回读，Format
    // immutable 的载体）。RoutePolicy 由 config.route 推导。
    std::expected<void, AudioError>
    start(const AudioCaptureConfig& config,
        AudioCaptureCallback block_callback,
        AudioCaptureEventCallback event_callback = { },
        AudioCaptureStateCallback state_callback = { }) noexcept;

    // 错误驱动的自动 restart（设备拔出/失效，§6 路径 1）：
    // 目标由 RoutePolicy::restart_target 推导（None -> nullopt；User ->
    // sticky 配置设备），走候选链。受共享重试预算约束（10s/3，超限 Fatal）。
    // 不改变路由策略：跟随系统的 fallback 是临时降级，用户意图不动；
    // 钉住意图失败即 Fatal（不被降级覆盖）。
    std::expected<SwitchResult, AudioError> restart_on_error() noexcept;

    // 路由状态轮询（§6 路径 2，由 ServerRuntime 的 control tick 每 500ms
    // 调用，已在生命周期串行路径内）。两步，查询与决策都收敛在本类，
    // 不污染 backend 与 runtime：
    //   1. 设备集合轮询（**所有归属**）：DeviceSetPoller 去抖后检查"正在采集
    //      的设备是否还在"。不在即 eager restart_on_error——钉住归属下它必然
    //      链耗尽落 Fatal（候选链只有 [target]），把"指定设备断了就直接退出"
    //      从依赖 backend 投递流错误变成主动保证。
    //   2. 仅跟随系统时查询该 source 方向的系统默认设备，与当前实际设备不同
    //      则 restart 跟随（与错误驱动共享重试预算）。钉住意图不查询也不跟随。
    // capture **没有**自动切回：钉住丢失是 Fatal，不存在"降级后等设备回来"的
    // 中间态（doc/devices_and_switching.md §5.3）。
    //
    // 返回值：本次调用是否执行了切换事务（switch_to / restart_on_error）。
    // true = 已执行（结果看 state()/last_switch_result()，可能成功也可能
    // Fatal）；false = 无事发生（设备集合与默认均未变 / 非跟随系统 / 非
    // Running / 预算超限直接 Fatal 未触事务）。决策者用它区分"事务处理了本次
    // 设备变化"与"纯轮询"，以吸收切换前后 latch 的滞留设备错误标志（对称
    // client 侧 PlaybackManager::on_devices_changed 的 bool 返回契约）。
    [[nodiscard]] bool tick() noexcept;

    // 停止采集并等待音频线程退出（AudioCapture::stop 契约：返回后
    // block_callback 不再被调用）。CaptureSwitchState -> Inactive。
    void stop() noexcept;

    // 生产者空档通知（可选）。switch 事务中「旧流已 stop、新流未 start」的
    // 时刻调用一次，由控制线程执行。
    //
    // 存在的理由：设备切换空档不是源内容缺口。runtime 持有 CaptureTimeline，
    // 在 hook 中调用 close_stream() 丢弃旧流墙钟锚点，由新设备首块重新锚定；
    // 环内残帧由各流切分器自行处理。本类只负责在生产者空档时通知。
    //
    // hook 必须快速返回、不得抛异常、不得调用本类的任何方法。
    void set_producer_gap_hook(std::function<void()> hook) noexcept;

    [[nodiscard]] bool available() const noexcept { return capture_ != nullptr; }

    [[nodiscard]] bool is_running() const noexcept
    {
        return capture_ != nullptr && capture_->is_running();
    }

    [[nodiscard]] bool has_pending_error() const noexcept
    {
        return capture_ != nullptr && capture_->has_pending_error();
    }

    [[nodiscard]] CaptureSwitchState state() const noexcept
    {
        return state_.load(std::memory_order_acquire);
    }

    // 意图归属（跨线程诊断投影；完整 RoutePolicy 含 std::string，仅控制线程
    // 可读）。取值即 aqua_route_mode 编码。
    [[nodiscard]] RouteIntentOwner intent_owner() const noexcept
    {
        return intent_owner_.load(std::memory_order_acquire);
    }

    // 完整路由策略（含 sticky intent）。只允许控制线程读取
    // （ServerRuntime 在 lifecycle_mutex_ 内调用）。
    [[nodiscard]] RoutePolicy route_policy() const noexcept
    {
        RoutePolicy policy { intent_owner(), kLossAction, std::nullopt };
        policy.intent = intent_;
        return policy;
    }

    // sticky 用户意图（诊断用）：仅 User 归属返回配置设备（fallback 降级
    // 不覆盖）；其余归属恒为空。
    //
    // 与 PlaybackManager::preferred_or_active_device() 不对称是有意的：
    // 采集侧没有钉住当前实际设备的语义，故不共用 request 系的名字。
    [[nodiscard]] std::optional<AudioDeviceId> preferred_device() const noexcept
    {
        if (intent_owner() == RouteIntentOwner::User) {
            return intent_;
        }
        return std::nullopt;
    }

    // 因 generation 不匹配而被丢弃的事件数（旧流的迟到讣告 / teardown 期间的
    // 临终事件）。非零说明 provenance 过滤真的拦下了东西。
    [[nodiscard]] std::uint64_t stale_events_dropped() const noexcept
    {
        return stale_events_dropped_.load(std::memory_order_relaxed);
    }

    // 因 generation 不匹配被丢弃的时间线状态事件数（与错误事件分开计数：
    // 两者语义不同，混在一个计数器里会让排障无法判断是"旧流错误"还是"旧流状态"）。
    [[nodiscard]] std::uint64_t stale_state_events_dropped() const noexcept
    {
        return stale_state_events_dropped_.load(std::memory_order_relaxed);
    }

    // 当前实际采集设备（成功 start 时缓存：候选解析结果；stop() 后 nullopt）。
    // 跟随系统默认用它比较「流当前设备」与「系统当前默认设备」。
    [[nodiscard]] std::optional<AudioDeviceId> active_device() const noexcept
    {
        return active_device_;
    }

    // 最近一次切换事务的结果（对称 PlaybackManager：outcome == None 表示
    // 尚未发生切换事务）。
    [[nodiscard]] std::optional<SwitchResult> last_switch_result() const noexcept
    {
        return last_switch_result_.load(std::memory_order_acquire);
    }

    // 回读采集流实际运行参数（start 成功前 / stop 后为默认值）。
    [[nodiscard]] AudioCaptureInfo info() const noexcept;

    // backend 流级诊断（WASAPI 统计；未运行返回零值）。
    [[nodiscard]] AudioCaptureStats stats() const noexcept
    {
        return capture_ != nullptr ? capture_->stats() : AudioCaptureStats { };
    }

private:
    // 回调持有：start() 传入的回调存放于此，restart 复用（对称
    // PlaybackManager::CallbackBundle；MoveOnlyFunction 不可拷贝，
    // 故以 shared_ptr 保活并包装转发）。
    struct CallbackBundle {
        AudioCaptureCallback block;
        AudioCaptureEventCallback event;
        AudioCaptureStateCallback state;
    };

    // 以 bundle 包装回调并转发给后端（start/restart 共用）。事件按 generation
    // 过滤：只放行 active_generation_ 的事件（provenance 契约的 manager 侧
    // 落点，对称 PlaybackManager::start_stream）。
    // 候选解析在此完成：device_manager_ 可用时把路由请求解析成具体设备 id
    // 再交给 backend（active_device_ 的记录来源）；解析失败该候选即失败
    // （如默认设备不存在 -> DeviceNotFound）。
    std::expected<void, AudioError>
    start_stream(const AudioCaptureConfig& route_config,
        const std::shared_ptr<CallbackBundle>& bundle,
        std::optional<AudioDeviceId>& resolved_device) noexcept;

    // 完整切换事务（restart_on_error / tick 跟随共用核心）：
    // 候选链去重、逐项尝试、格式校验、状态与结果维护。
    std::expected<SwitchResult, AudioError>
    switch_to(std::optional<AudioDeviceId> target) noexcept;

    // 共享重试预算（§5 防抖：错误驱动 + 默认变化驱动合并计数）：
    // 窗口内有余量则消费并返回 true；超限返回 false（调用方按链耗尽
    // 处理，进入 Fatal）。
    [[nodiscard]] bool consume_restart_budget() noexcept;
    // 默认设备跟随额度（独立于上面的错误预算）：
    // 对称 PlaybackManager。耗尽只限速跟随，不落 Fatal、不消耗错误预算。
    // 时钟自采（与 consume_restart_budget 同口径），调用方不传 now。
    [[nodiscard]] bool consume_follow_budget() noexcept;

    // 写入路由策略并同步跨线程诊断投影（唯一写者）。
    void set_policy(RoutePolicy policy) noexcept;

    // 设备集合变化的 capture 侧决策（tick 第 1 步调用）：只关心"正在采集的
    // 设备是否还在"。仍在 -> 不动作（插拔的是别的设备，与 capture 无关；跟随
    // 系统的默认变化由 tick 第 2 步覆盖）。已消失 -> eager restart_on_error，
    // 目标与候选链由 RoutePolicy 推导（钉住 -> [intent] -> 解析失败 -> Fatal）。
    // 返回 true = 已执行事务（对称 PlaybackManager::on_devices_changed 契约）。
    bool on_device_set_changed(const std::vector<AudioDeviceId>& present) noexcept;

    // previous_active_device：成功 start 时落盘的实际设备（生命周期
    // 状态），其次退回当前请求值。不依赖 backend 实时状态（capture
    // 无设备回读；错误后 resolve 亦可能失败）。
    [[nodiscard]] std::optional<AudioDeviceId> previous_active_device() const noexcept;

    std::unique_ptr<AudioCapture> capture_;
    // 设备系统入口（候选解析 + tick 轮询默认设备）；测试构造可为 nullptr。
    AudioDeviceManager* device_manager_ = nullptr;
    // 设备集合轮询（tick 第 1 步）。方向取决于 config.source，故在 start()
    // 建；device_manager_ 为空或方向为 NONE 时保持 nullopt，tick 跳过轮询。
    std::optional<DeviceSetPoller> device_poller_;
    // 生产者空档通知（ServerRuntime 用它丢弃 CaptureTimeline 的旧流墙钟锚点）。
    // 仅在控制线程调用（switch 事务内），不需要与查询同步。
    std::function<void()> producer_gap_hook_;
    std::shared_ptr<CallbackBundle> callbacks_;
    // 路由配置（source + AudioRoute + 钉死的会话 format + buffer 参数）。
    AudioCaptureConfig active_config_ { };
    // 最近一次成功 start 的实际设备（候选解析结果；stop() 清空）。
    std::optional<AudioDeviceId> active_device_;

    // ---- 路由策略（取代原先并行的 route_mode_ + preferred_device_）----
    // intent_owner_ 是跨线程诊断投影；intent_ 是 sticky 用户意图
    // （= CLI 配置值），含 std::string 故仅控制线程访问。fallback 降级
    // （active_config_.route 被覆写为兜底设备）不影响 intent_。
    // 两者只由 set_policy() 写入。
    std::atomic<RouteIntentOwner> intent_owner_ { RouteIntentOwner::None };
    std::optional<AudioDeviceId> intent_;

    // ---- 流归属（provenance）----
    // backend 每次成功 start() 递增 generation；事件带自己的 generation。
    // active_generation_ 是本类认可的「当前流」，事务开始时先置为
    // kNoStreamGeneration，使 teardown 期间的事件在 manager 侧即被丢弃。
    std::atomic<StreamGeneration> active_generation_ { kNoStreamGeneration };
    std::atomic<std::uint64_t> stale_events_dropped_ { 0 };
    std::atomic<std::uint64_t> stale_state_events_dropped_ { 0 };

    std::atomic<CaptureSwitchState> state_ { CaptureSwitchState::Inactive };
    std::atomic<SwitchResult> last_switch_result_ { };

    // 重试窗口（仅控制线程访问，与生命周期方法同线程串行）：
    // 错误驱动 restart 在窗口内最多 kMaxErrorRestarts 次（§5），
    // 耗尽即 Fatal。默认设备跟随不在此列——
    // 它有下面那套独立额度（对称 PlaybackManager）。
    static constexpr auto kRetryWindow = config::CAPTURE_RETRY_WINDOW;
    static constexpr unsigned kMaxErrorRestarts = config::CAPTURE_MAX_ERROR_RESTARTS;
    std::chrono::steady_clock::time_point window_start_
        = std::chrono::steady_clock::now();
    unsigned error_restarts_in_window_ = 0;

    // ---- 默认设备跟随额度（与错误预算完全独立）----
    // 默认设备变化是用户操作，不是设备丢失；耗尽只"本窗口内不再跟随"，
    // 流仍然跑在当前设备上。旧实现与错误预算共用一个计数器，
    // 用户连拨三次默认设备就把采集预算烧光。
    static constexpr auto kFollowWindow = config::CAPTURE_FOLLOW_WINDOW;
    static constexpr unsigned kMaxFollows = config::CAPTURE_MAX_FOLLOWS;
    std::chrono::steady_clock::time_point follow_window_start_
        = std::chrono::steady_clock::now();
    unsigned follow_restarts_in_window_ = 0;
    bool follow_suppressed_logged_ = false;
};

} // namespace aqua::audio

#endif // AQUA_AUDIO_CAPTURE_CAPTURE_MANAGER_H
