// C API host 冒烟测试：不依赖真 server / 真音频设备。
// 覆盖：版本/枚举名查询、参数校验、生命周期状态机（Created → START_FAILED →
// Stopped）、诊断快照与连接结果的契约，以及 v2 毫秒配置入口
// （ABI/结构体冻结、present 位语义、七字段映射与 Core 校验委托）。

#include "aqua/c_api/aqua_capi.h"

// 私有测试缝：与 aqua_capi.cpp 共用同一份配置装配实现（不是测试副本）。
#include "aqua_capi_config.h"
// JNI DoubleArray 负载的装配实现：Android 的 nativeCreateV2 与 host 测试共用。
#include "aqua_capi_jni_config.h"

#include "aqua/audio/playback/playout/playout_config.h"
#include "aqua/runtime/client_runtime_config.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstddef>
#include <limits>
#include <optional>
#include <string>

namespace {

aqua_client_config_t make_config(const char* rpc_ip, uint16_t rpc_port)
{
    aqua_client_config_t cfg { };
    cfg.rpc_ip = rpc_ip;
    cfg.rpc_port = rpc_port;
    cfg.client_name = "capi-smoke";
    cfg.jb_capacity_slots = 0; // 0 = core 默认
    cfg.heartbeat_handshake_interval_ms = 0; // 0 = core 默认
    cfg.playback_frames_per_buffer = 0; // 0 = backend 默认
    cfg.udp_force_port = 0; // 0 = server 通告
    cfg.log_level = -1; // 保持当前级别
    cfg.playback_low_latency = 0; // Android/AAudio: NONE + SHARED 默认
    return cfg;
}

aqua_client_ms_config_t make_ms_config()
{
    aqua_client_ms_config_t ms { };
    ms.struct_size = static_cast<uint32_t>(sizeof(aqua_client_ms_config_t));
    ms.abi_version = AQUA_CAPI_ABI_VERSION;
    return ms;
}

// 所有 v1 可映射字段都填上非默认值：用于证明"ms 置位胜出 / 显式 0 压掉 legacy"。
aqua_client_config_t make_populated_legacy_config()
{
    auto cfg = make_config("127.0.0.1", 59999);
    cfg.jb_capacity_slots = 17;
    cfg.heartbeat_handshake_interval_ms = 250;
    cfg.playback_frames_per_buffer = 480;
    cfg.udp_force_port = 50000;
    cfg.playback_low_latency = 1;
    cfg.playback_prefer_current = 1;
    cfg.playback_device_id = "android:2";
    cfg.jb_fixed_target = 1;
    cfg.jb_disable_concealment = 1;
    cfg.jb_min_target_slots = 3;
    cfg.jb_stall_peak_cap_slots = 12.0;
    cfg.jb_stall_peak_decay_ms_per_sec = 5.0;
    cfg.jb_stall_threshold_packets = 7.0;
    cfg.jb_underrun_penalty_slots = 4.0;
    return cfg;
}

aqua::runtime::ClientRuntimeConfig build_config(const aqua_client_config_t& cfg,
    const aqua_client_ms_config_t* ms)
{
    return aqua::capi::detail::build_runtime_config(cfg, ms);
}

void expect_same_config(const aqua::runtime::ClientRuntimeConfig& a,
    const aqua::runtime::ClientRuntimeConfig& b)
{
    EXPECT_EQ(a.rpc_ip, b.rpc_ip);
    EXPECT_EQ(a.rpc_port, b.rpc_port);
    EXPECT_EQ(a.client_name, b.client_name);
    EXPECT_EQ(a.playout_capacity_ms, b.playout_capacity_ms);
    EXPECT_EQ(a.playout_capacity_slots, b.playout_capacity_slots);
    EXPECT_EQ(a.heartbeat_handshake_interval, b.heartbeat_handshake_interval);
    EXPECT_EQ(a.playback.frames_per_buffer, b.playback.frames_per_buffer);
    EXPECT_EQ(a.playback.low_latency, b.playback.low_latency);
    EXPECT_EQ(a.playback.route.authority, b.playback.route.authority);
    EXPECT_EQ(a.playback.route.device, b.playback.route.device);
    EXPECT_EQ(a.udp_force_port, b.udp_force_port);
    EXPECT_EQ(a.playback_prefer_current, b.playback_prefer_current);
    EXPECT_EQ(a.playout_adaptive_target, b.playout_adaptive_target);
    EXPECT_EQ(a.playout_pcm_concealment, b.playout_pcm_concealment);
    EXPECT_EQ(a.playout_startup_target_ms, b.playout_startup_target_ms);
    EXPECT_EQ(a.playout_startup_target_slots, b.playout_startup_target_slots);
    EXPECT_EQ(a.playout_fixed_target_ms, b.playout_fixed_target_ms);
    EXPECT_EQ(a.playout_floor_target_ms, b.playout_floor_target_ms);
    EXPECT_EQ(a.playout_stall_peak_cap_ms, b.playout_stall_peak_cap_ms);
    EXPECT_EQ(a.playout_stall_peak_cap_slots, b.playout_stall_peak_cap_slots);
    EXPECT_EQ(a.estimator_stall_peak_decay_ms_per_sec,
        b.estimator_stall_peak_decay_ms_per_sec);
    EXPECT_EQ(a.estimator_stall_threshold_ms, b.estimator_stall_threshold_ms);
    EXPECT_EQ(a.estimator_stall_threshold_packets, b.estimator_stall_threshold_packets);
}

} // namespace

TEST(AquaCapiTest, VersionAndEnumNames)
{
    EXPECT_NE(aqua_version(), nullptr);
    EXPECT_STRNE(aqua_version(), "");

    EXPECT_STREQ(aqua_runtime_state_name(AQUA_STATE_CREATED), "created");
    EXPECT_STREQ(aqua_runtime_state_name(AQUA_STATE_RUNNING), "running");
    EXPECT_STREQ(aqua_runtime_state_name(AQUA_STATE_STOPPED), "stopped");
    EXPECT_STREQ(aqua_runtime_state_name(-1), "unknown");

    EXPECT_STREQ(aqua_audio_error_name(AQUA_AUDIO_NONE), "none");
    EXPECT_STREQ(aqua_audio_error_name(AQUA_AUDIO_FORMAT_UNSUPPORTED), "format_unsupported");
    EXPECT_STREQ(aqua_audio_error_name(999), "unknown");
}

TEST(AquaCapiTest, CreateRejectsInvalidArguments)
{
    EXPECT_EQ(aqua_client_create(nullptr), nullptr);

    auto cfg = make_config("127.0.0.1", 50052);
    cfg.rpc_ip = nullptr;
    EXPECT_EQ(aqua_client_create(&cfg), nullptr);

    cfg = make_config("", 50052);
    EXPECT_EQ(aqua_client_create(&cfg), nullptr);
}

TEST(AquaCapiTest, LifecycleCreatedToFailedStartToStopped)
{
    // 指向本机无人监听的端口：控制面连接失败（阻塞至 core 超时）。
    auto cfg = make_config("127.0.0.1", 59999);
    aqua_client_t* client = aqua_client_create(&cfg);
    ASSERT_NE(client, nullptr);

    // Created 态：状态/诊断/连接结果契约。
    EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_CREATED);
    EXPECT_EQ(aqua_client_get_last_audio_error(client), AQUA_AUDIO_NONE);
    EXPECT_EQ(aqua_client_get_audio_error_epoch(client), 0U);

    // 设备事件推送：未连接为 no-op（快照作基线），不崩溃。
    const char* ids[] = { "android:2", "android:3" };
    aqua_client_notify_devices_changed(client, ids, 2);
    aqua_client_notify_devices_changed(client, nullptr, 0);

    aqua_client_diagnostics_t diag { };
    ASSERT_EQ(aqua_client_get_diagnostics(client, &diag), AQUA_OK);
    EXPECT_EQ(diag.state, AQUA_STATE_CREATED);
    EXPECT_EQ(diag.net.rx_packets, 0U);
    EXPECT_DOUBLE_EQ(diag.jitter_buffer.water_level, 0.0);
    EXPECT_EQ(diag.playback.pull_calls, 0U);
    EXPECT_EQ(aqua_client_get_diagnostics(client, nullptr), AQUA_ERR_INVALID_ARGUMENT);

    // 延迟账本是**独立的模块分组**：自带 field_count，不受扁平数组契约影响。
    aqua_client_ledger_t ledger { };
    ASSERT_EQ(aqua_client_get_ledger(client, &ledger), AQUA_OK);
    EXPECT_EQ(ledger.field_count, AQUA_LEDGER_FIELD_COUNT);
    // 未连接时没有测量值：账本是自洽的空账本（各段之和 == 总和 == 0）。
    EXPECT_DOUBLE_EQ(ledger.total_ms, ledger.sum_ms);
    EXPECT_DOUBLE_EQ(ledger.unaccounted_ms, 0.0);
    EXPECT_EQ(ledger.total_ms, 0.0);
    EXPECT_EQ(aqua_client_get_ledger(client, nullptr), AQUA_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(aqua_client_get_ledger(nullptr, &ledger), AQUA_ERR_INVALID_ARGUMENT);

    // 运行状态分组：与扁平数组里的同名字段必须一致（迁移期两者并存，不能各说各话）。
    aqua_client_state_t state { };
    ASSERT_EQ(aqua_client_get_state_diag(client, &state), AQUA_OK);
    EXPECT_EQ(state.field_count, AQUA_STATE_FIELD_COUNT);
    EXPECT_EQ(state.state, diag.state);
    EXPECT_EQ(state.playback_running, diag.playback_running);
    EXPECT_EQ(state.playback_state, diag.playback_state);
    EXPECT_EQ(state.route_mode, diag.route_mode);
    EXPECT_EQ(state.switch_outcome, diag.switch_outcome);
    EXPECT_EQ(state.switch_error, diag.switch_error);
    EXPECT_EQ(aqua_client_get_state_diag(client, nullptr), AQUA_ERR_INVALID_ARGUMENT);

    // 输出流几何分组：未 start 时没有流，字段全 0，但字段数必须正确。
    aqua_client_stream_diag_t stream { };
    ASSERT_EQ(aqua_client_get_stream_diag(client, &stream), AQUA_OK);
    EXPECT_EQ(stream.field_count, AQUA_STREAM_DIAG_FIELD_COUNT);
    EXPECT_EQ(stream.backend, 0U);
    EXPECT_EQ(stream.engine_period_frames, 0U);
    EXPECT_EQ(stream.engine_resampling, 0U);
    EXPECT_DOUBLE_EQ(stream.endpoint_latency_ms, 0.0);
    EXPECT_EQ(aqua_client_get_stream_diag(client, nullptr), AQUA_ERR_INVALID_ARGUMENT);

    // 网络数据面分组：未连接时计数为 0，但字段数必须正确、且与扁平数组一致。
    aqua_client_net_diag_t net { };
    ASSERT_EQ(aqua_client_get_net_diag(client, &net), AQUA_OK);
    EXPECT_EQ(net.field_count, AQUA_NET_DIAG_FIELD_COUNT);
    EXPECT_EQ(net.rx_packets, 0U);
    EXPECT_EQ(net.tx_packets, 0U);
    EXPECT_EQ(net.udp_family, 0);
    EXPECT_DOUBLE_EQ(net.estimator_jitter_ms, 0.0);
    EXPECT_EQ(aqua_client_get_net_diag(client, nullptr), AQUA_ERR_INVALID_ARGUMENT);

    // 抖动缓冲分组：未连接时无播放头（anchored=0），字段数必须正确。
    aqua_client_jb_diag_t jb { };
    ASSERT_EQ(aqua_client_get_jb_diag(client, &jb), AQUA_OK);
    EXPECT_EQ(jb.field_count, AQUA_JB_DIAG_FIELD_COUNT);
    EXPECT_EQ(jb.anchored, 0U);
    EXPECT_EQ(jb.lead_slots, 0U);
    EXPECT_DOUBLE_EQ(jb.water_level, 0.0);
    EXPECT_DOUBLE_EQ(jb.rate_ratio, 1.0); // 速率执行器未启用时倍率恒为 1
    // 与扁平数组同源：两处必须一致（迁移期并存，不能各说各话）。
    EXPECT_DOUBLE_EQ(jb.water_level, diag.jitter_buffer.water_level);
    EXPECT_EQ(jb.pull_calls, diag.jitter_buffer.pull_calls);
    EXPECT_EQ(aqua_client_get_jb_diag(client, nullptr), AQUA_ERR_INVALID_ARGUMENT);

    // 播放执行分组：未 start 时全部为 0；与扁平数组同源，两处必须一致。
    aqua_client_playback_diag_t pb { };
    ASSERT_EQ(aqua_client_get_playback_diag(client, &pb), AQUA_OK);
    EXPECT_EQ(pb.field_count, AQUA_PLAYBACK_DIAG_FIELD_COUNT);
    EXPECT_EQ(pb.pull_calls, 0U);
    EXPECT_EQ(pb.callback_overruns, 0U);
    EXPECT_EQ(pb.pull_calls, diag.playback.pull_calls);
    EXPECT_EQ(pb.empty_event_skips, diag.empty_event_skips); // 扁平数组的 tail 字段是顶层的
    EXPECT_EQ(aqua_client_get_playback_diag(client, nullptr), AQUA_ERR_INVALID_ARGUMENT);

    // 决策层分组：未连接时没有控制器，但仍然要能读，且与扁平数组同源一致。
    // 注意 tail_p99_ms 的**负值**语义（窗未满）必须原样透过 uAPI 保留。
    aqua_client_jc_diag_t jc { };
    ASSERT_EQ(aqua_client_get_jc_diag(client, &jc), AQUA_OK);
    EXPECT_EQ(jc.field_count, AQUA_JC_DIAG_FIELD_COUNT);
    EXPECT_EQ(jc.desired_slots, 0U);
    EXPECT_EQ(jc.desired_slots, diag.jitter_control.desired_slots);
    EXPECT_EQ(jc.path, diag.jitter_control.path);
    EXPECT_DOUBLE_EQ(jc.tail_p99_ms, diag.jitter_control.tail_p99_ms);
    EXPECT_EQ(aqua_client_get_jc_diag(client, nullptr), AQUA_ERR_INVALID_ARGUMENT);

    // 存店播放分组：未连接时 store 未启用，与扁平数组逐值一致。
    aqua_client_store_diag_t store { };
    ASSERT_EQ(aqua_client_get_store_diag(client, &store), AQUA_OK);
    EXPECT_EQ(store.field_count, AQUA_STORE_DIAG_FIELD_COUNT);
    EXPECT_EQ(store.enabled, 0U);
    // 状态机恢复计数字段存在（未连接时全 0），与 po{} 同口径。
    EXPECT_EQ(store.drop_events, 0U);
    EXPECT_EQ(store.drop_frames, 0U);
    EXPECT_EQ(store.resync_events, 0U);
    // 漂移/PI/地板观测字段存在（未连接时无估计/无环，全 0、drift_valid=0）。
    EXPECT_DOUBLE_EQ(store.drift_ppm, 0.0);
    EXPECT_EQ(store.drift_valid, 0U);
    EXPECT_DOUBLE_EQ(store.bl_ewma_ms, 0.0);
    EXPECT_DOUBLE_EQ(store.rate_integral, 0.0);
    EXPECT_DOUBLE_EQ(store.drift_floor_ms, 0.0);
    EXPECT_EQ(aqua_client_get_store_diag(client, nullptr), AQUA_ERR_INVALID_ARGUMENT);

    aqua_connect_result_t cr { };
    EXPECT_EQ(aqua_client_get_connect_result(client, &cr), AQUA_ERR_NOT_CONNECTED);

    // 启动失败 → Stopped（一次性生命周期，destroy 释放）。
    EXPECT_EQ(aqua_client_start(client), AQUA_ERR_START_FAILED);
    EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_STOPPED);

    // stop 幂等；destroy 隐式 stop，不崩溃。
    EXPECT_EQ(aqua_client_stop(client), AQUA_OK);
    aqua_client_destroy(client);
}

TEST(AquaCapiTest, FailedStartIsNotRetryable)
{
    // 一次性生命周期：失败的 handle 重调 start 必须拒绝（START_FAILED），
    // 不得挂死、不得拉起第二个监督线程；destroy 照常释放。
    auto cfg = make_config("127.0.0.1", 59999);
    aqua_client_t* client = aqua_client_create(&cfg);
    ASSERT_NE(client, nullptr);

    ASSERT_EQ(aqua_client_start(client), AQUA_ERR_START_FAILED);
    ASSERT_EQ(aqua_client_get_state(client), AQUA_STATE_STOPPED);

    EXPECT_EQ(aqua_client_start(client), AQUA_ERR_START_FAILED);
    EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_STOPPED);

    EXPECT_EQ(aqua_client_stop(client), AQUA_OK);
    aqua_client_destroy(client);
}

TEST(AquaCapiTest, NullHandleQueriesAreSafe)
{
    EXPECT_EQ(aqua_client_get_state(nullptr), -1);
    EXPECT_EQ(aqua_client_get_last_audio_error(nullptr), -1);
    EXPECT_EQ(aqua_client_get_audio_error_epoch(nullptr), 0U);
    EXPECT_EQ(aqua_client_get_diagnostics(nullptr, nullptr), AQUA_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(aqua_client_get_connect_result(nullptr, nullptr), AQUA_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(aqua_client_start(nullptr), AQUA_ERR_INVALID_ARGUMENT);
    EXPECT_EQ(aqua_client_stop(nullptr), AQUA_ERR_INVALID_ARGUMENT);
    const char* ids[] = { "android:2" };
    aqua_client_notify_devices_changed(nullptr, ids, 1); // no-op，不得崩溃
    aqua_client_destroy(nullptr); // no-op，不得崩溃
}

// 重复 create/destroy 循环：守护 core logger 只初始化一次（call_once 契约），
// 且 handle 一进一出不泄漏。
TEST(AquaCapiTest, CreateDestroyCycleIsRepeatable)
{
    auto cfg = make_config("127.0.0.1", 59999);
    for (int i = 0; i < 3; ++i) {
        aqua_client_t* client = aqua_client_create(&cfg);
        ASSERT_NE(client, nullptr);
        EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_CREATED);
        aqua_client_destroy(client);
    }
}

// jb_fixed_target 的 C ABI 语义冻结：非 0 = 历史固定 4 槽（**不是**毫秒映射）。
// create 必须接受它；真实槽数/评估行为由 core 的 legacy 路径保证（回归在
// aqua_runtime_tests 的 ClientRuntimeFixedTargetTest.LegacyFixedBoolStillStartsAtFourSlots）。
TEST(AquaCapiTest, CreateAcceptsLegacyFixedTargetWithoutMillisecondMapping)
{
    auto cfg = make_config("127.0.0.1", 59999);
    cfg.jb_fixed_target = 1; // 非 0 = 固定 target（历史 4 槽语义）
    aqua_client_t* client = aqua_client_create(&cfg);
    ASSERT_NE(client, nullptr) << "jb_fixed_target 非 0 不是非法配置";
    EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_CREATED);
    aqua_client_destroy(client);
}

// 起步目标播放设备（playback_device_id）：NULL/空串/有值三种形态 create
// 均接受（设备有效性校验推迟到 start，由 core 回退系统默认兜底）。
TEST(AquaCapiTest, CreateAcceptsInitialPlaybackDevice)
{
    auto cfg = make_config("127.0.0.1", 59999);

    cfg.playback_device_id = nullptr;
    aqua_client_t* c1 = aqua_client_create(&cfg);
    ASSERT_NE(c1, nullptr);
    aqua_client_destroy(c1);

    cfg.playback_device_id = "";
    aqua_client_t* c2 = aqua_client_create(&cfg);
    ASSERT_NE(c2, nullptr);
    aqua_client_destroy(c2);

    cfg.playback_device_id = "android:2";
    aqua_client_t* c3 = aqua_client_create(&cfg);
    ASSERT_NE(c3, nullptr);
    EXPECT_EQ(aqua_client_get_state(c3), AQUA_STATE_CREATED);
    aqua_client_destroy(c3);
}

// ---- v2：aqua_client_ms_config_t / aqua_client_create_ex ----

// v1 结构体是已发布 ABI：最后字段之后不得再追加字段（"尾部追加"只在源码
// 层面兼容，二进制层面会越界）。LP64（Windows x64 / Android arm64）下同时
// 锁定总大小与关键偏移，防止无意重排。
static_assert(offsetof(aqua_client_config_t, jb_underrun_penalty_slots)
        + sizeof(double) == sizeof(aqua_client_config_t),
    "aqua_client_config_t must not grow: tail-append is not binary-safe");
static_assert(sizeof(void*) != 8 || sizeof(aqua_client_config_t) == 112,
    "aqua_client_config_t v1 size changed");
static_assert(sizeof(void*) != 8
        || offsetof(aqua_client_config_t, jb_capacity_slots) == 24ULL,
    "aqua_client_config_t v1 field offset changed");
static_assert(sizeof(void*) != 8
        || offsetof(aqua_client_config_t, jb_stall_peak_cap_slots) == 80ULL,
    "aqua_client_config_t v1 field offset changed");

// v2 结构体布局是调用方按字节填充的契约（四个 u32 头 + 七个 double）。
static_assert(offsetof(aqua_client_ms_config_t, struct_size) == 0ULL);
static_assert(offsetof(aqua_client_ms_config_t, abi_version) == 4ULL);
static_assert(offsetof(aqua_client_ms_config_t, present) == 8ULL);
static_assert(offsetof(aqua_client_ms_config_t, reserved) == 12ULL);
static_assert(offsetof(aqua_client_ms_config_t, playout_capacity_ms) == 16ULL);
static_assert(offsetof(aqua_client_ms_config_t, playout_startup_target_ms) == 24ULL);
static_assert(offsetof(aqua_client_ms_config_t, playout_fixed_target_ms) == 32ULL);
static_assert(offsetof(aqua_client_ms_config_t, playout_floor_target_ms) == 40ULL);
static_assert(offsetof(aqua_client_ms_config_t, playout_stall_peak_cap_ms) == 48ULL);
static_assert(offsetof(aqua_client_ms_config_t, estimator_stall_peak_decay_ms_per_sec) == 56ULL);
static_assert(offsetof(aqua_client_ms_config_t, estimator_stall_threshold_ms) == 64ULL);
static_assert(sizeof(aqua_client_ms_config_t) == 72ULL,
    "aqua_client_ms_config_t layout changed");

TEST(AquaCapiTest, AbiVersionAndFrozenCStructLayouts)
{
    EXPECT_EQ(aqua_client_abi_version(), AQUA_CAPI_ABI_VERSION);
    EXPECT_EQ(AQUA_CAPI_ABI_VERSION, 2u);
    EXPECT_EQ(static_cast<uint32_t>(AQUA_MS_CAPACITY), 1u << 0);
    EXPECT_EQ(static_cast<uint32_t>(AQUA_MS_STARTUP_TARGET), 1u << 1);
    EXPECT_EQ(static_cast<uint32_t>(AQUA_MS_FIXED_TARGET), 1u << 2);
    EXPECT_EQ(static_cast<uint32_t>(AQUA_MS_FLOOR_TARGET), 1u << 3);
    EXPECT_EQ(static_cast<uint32_t>(AQUA_MS_STALL_PEAK_CAP), 1u << 4);
    EXPECT_EQ(static_cast<uint32_t>(AQUA_MS_STALL_DECAY), 1u << 5);
    EXPECT_EQ(static_cast<uint32_t>(AQUA_MS_STALL_THRESHOLD), 1u << 6);
    EXPECT_EQ(static_cast<uint32_t>(AQUA_MS_ALL), (1u << 7) - 1);
}

TEST(AquaCapiTest, CreateExNullMsIsLegacyIdentical)
{
    const auto legacy = make_populated_legacy_config();
    const auto base = build_config(legacy, nullptr);

    // v1 映射的关键值抽查（完整行为仍由既有 runtime/CLI 回归覆盖）。
    EXPECT_EQ(base.playout_capacity_slots, 17u);
    EXPECT_DOUBLE_EQ(base.playout_capacity_ms, aqua::config::PLAYOUT_DEFAULT_CAPACITY_MS);
    EXPECT_EQ(base.playout_startup_target_slots, 3u);
    EXPECT_DOUBLE_EQ(base.playout_startup_target_ms,
        aqua::config::PLAYOUT_DEFAULT_STARTUP_TARGET_MS);
    EXPECT_FALSE(base.playout_adaptive_target);
    EXPECT_FALSE(base.playout_pcm_concealment);
    EXPECT_DOUBLE_EQ(base.playout_stall_peak_cap_slots, 12.0);
    EXPECT_DOUBLE_EQ(base.playout_stall_peak_cap_ms, -1.0);
    EXPECT_DOUBLE_EQ(base.estimator_stall_peak_decay_ms_per_sec, 5.0);
    EXPECT_DOUBLE_EQ(base.estimator_stall_threshold_packets, 7.0);
    EXPECT_DOUBLE_EQ(base.estimator_stall_threshold_ms, -1.0);
    EXPECT_EQ(base.playback.route.device,
        std::optional<aqua::audio::AudioDeviceId>(aqua::audio::AudioDeviceId("android:2")));

    // present=0 的 v2 结构（值字段全是 NaN 垃圾）必须与 NULL 走同一条 legacy
    // 装配路径；未置位字段一个都不能被读。
    auto empty = make_ms_config();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    empty.playout_capacity_ms = nan;
    empty.playout_startup_target_ms = nan;
    empty.playout_fixed_target_ms = nan;
    empty.playout_floor_target_ms = nan;
    empty.playout_stall_peak_cap_ms = nan;
    empty.estimator_stall_peak_decay_ms_per_sec = nan;
    empty.estimator_stall_threshold_ms = nan;
    expect_same_config(base, build_config(legacy, &empty));

    // 两个 create 入口在 Created 态可观察行为一致（共用同一装配函数）。
    aqua_client_t* v1 = aqua_client_create(&legacy);
    aqua_client_t* v2 = aqua_client_create_ex(&legacy, nullptr);
    ASSERT_NE(v1, nullptr);
    ASSERT_NE(v2, nullptr);
    EXPECT_EQ(aqua_client_get_state(v1), AQUA_STATE_CREATED);
    EXPECT_EQ(aqua_client_get_state(v2), AQUA_STATE_CREATED);
    aqua_client_destroy(v1);
    aqua_client_destroy(v2);
}

TEST(AquaCapiTest, CreateExRejectsMalformedMsStruct)
{
    auto cfg = make_config("127.0.0.1", 59999);
    auto ms = make_ms_config();

    // 合法：NULL（legacy）与 present=0（空位图）都必须被接受。
    aqua_client_t* legacy = aqua_client_create_ex(&cfg, nullptr);
    ASSERT_NE(legacy, nullptr);
    aqua_client_destroy(legacy);
    aqua_client_t* empty = aqua_client_create_ex(&cfg, &ms);
    ASSERT_NE(empty, nullptr);
    aqua_client_destroy(empty);

    EXPECT_EQ(aqua_client_create_ex(nullptr, nullptr), nullptr);
    EXPECT_EQ(aqua_client_create_ex(nullptr, &ms), nullptr);

    ms = make_ms_config();
    ms.struct_size = static_cast<uint32_t>(sizeof(aqua_client_ms_config_t) - 1);
    EXPECT_EQ(aqua_client_create_ex(&cfg, &ms), nullptr) << "struct_size 过小必须拒绝";

    ms = make_ms_config();
    ms.abi_version = AQUA_CAPI_ABI_VERSION - 1;
    EXPECT_EQ(aqua_client_create_ex(&cfg, &ms), nullptr) << "旧 abi_version 必须拒绝";

    ms = make_ms_config();
    ms.abi_version = AQUA_CAPI_ABI_VERSION + 1;
    EXPECT_EQ(aqua_client_create_ex(&cfg, &ms), nullptr) << "未来 abi_version 必须拒绝";

    ms = make_ms_config();
    ms.reserved = 1;
    EXPECT_EQ(aqua_client_create_ex(&cfg, &ms), nullptr) << "reserved 必须为 0";

    ms = make_ms_config();
    ms.present = AQUA_MS_ALL + 1u;
    EXPECT_EQ(aqua_client_create_ex(&cfg, &ms), nullptr) << "未知 present 位必须拒绝";

    ms = make_ms_config();
    ms.present = 0x80000000u;
    EXPECT_EQ(aqua_client_create_ex(&cfg, &ms), nullptr) << "高位 present 必须拒绝";

    // struct_size 更大 = 调用方来自更新的头：允许，本库只读已知字段。
    ms = make_ms_config();
    ms.struct_size = static_cast<uint32_t>(sizeof(aqua_client_ms_config_t) + 8);
    aqua_client_t* larger = aqua_client_create_ex(&cfg, &ms);
    ASSERT_NE(larger, nullptr);
    aqua_client_destroy(larger);
}

TEST(AquaCapiTest, MsConfigWinsOverLegacy)
{
    const auto legacy = make_populated_legacy_config();
    auto ms = make_ms_config();
    ms.present = AQUA_MS_ALL;
    ms.playout_capacity_ms = 250.0;
    ms.playout_startup_target_ms = 33.0;
    ms.playout_fixed_target_ms = 20.0;
    ms.playout_floor_target_ms = 0.0;
    ms.playout_stall_peak_cap_ms = 60.0;
    ms.estimator_stall_peak_decay_ms_per_sec = 9.5;
    ms.estimator_stall_threshold_ms = 23.5;

    const auto cfg = build_config(legacy, &ms);
    EXPECT_DOUBLE_EQ(cfg.playout_capacity_ms, 250.0);
    EXPECT_EQ(cfg.playout_capacity_slots, 0u) << "legacy 17 槽必须被毫秒值压掉";
    EXPECT_DOUBLE_EQ(cfg.playout_startup_target_ms, 33.0);
    EXPECT_EQ(cfg.playout_startup_target_slots, 0u) << "legacy 3 槽必须被压掉";
    EXPECT_DOUBLE_EQ(cfg.playout_fixed_target_ms, 20.0);
    EXPECT_FALSE(cfg.playout_adaptive_target) << "fixed>0 必须关闭自适应";
    EXPECT_DOUBLE_EQ(cfg.playout_floor_target_ms, 0.0);
    EXPECT_DOUBLE_EQ(cfg.playout_stall_peak_cap_ms, 60.0);
    EXPECT_DOUBLE_EQ(cfg.playout_stall_peak_cap_slots, -1.0) << "legacy 槽口径必须被压掉";
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_peak_decay_ms_per_sec, 9.5);
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_ms, 23.5);
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_packets,
        aqua::config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS)
        << "ms 置位后旧包周期字段必须回到默认，不能再参与回退";

    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_playout_stall_cap_ms(cfg, 5.0), 60.0);
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_estimator_stall_threshold_ms(cfg, 5.0), 23.5);
    const auto mode = aqua::runtime::resolve_playout_target_mode(cfg);
    EXPECT_TRUE(mode.fixed);
    EXPECT_DOUBLE_EQ(mode.fixed_ms, 20.0);
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());

    // fixed 位仍置位但值为 0：回到自适应，并压掉 legacy 的 jb_fixed_target。
    ms.playout_fixed_target_ms = 0.0;
    ms.playout_floor_target_ms = 25.0;
    const auto adaptive = build_config(legacy, &ms);
    EXPECT_TRUE(adaptive.playout_adaptive_target);
    EXPECT_DOUBLE_EQ(adaptive.playout_fixed_target_ms, 0.0);
    EXPECT_DOUBLE_EQ(adaptive.playout_floor_target_ms, 25.0);
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(adaptive).has_value());
}

TEST(AquaCapiTest, MsConfigExplicitZeroSuppressesLegacy)
{
    const auto legacy = make_populated_legacy_config();
    auto ms = make_ms_config();
    ms.present = AQUA_MS_ALL;
    ms.playout_capacity_ms = 0.0;
    ms.playout_startup_target_ms = 0.0;
    ms.playout_fixed_target_ms = 0.0;
    ms.playout_floor_target_ms = 0.0;
    ms.playout_stall_peak_cap_ms = 0.0;
    ms.estimator_stall_peak_decay_ms_per_sec = 0.0;
    ms.estimator_stall_threshold_ms = 0.0;

    const auto cfg = build_config(legacy, &ms);
    EXPECT_DOUBLE_EQ(cfg.playout_capacity_ms, 0.0);
    EXPECT_EQ(cfg.playout_capacity_slots, 0u) << "explicit 0 必须压掉 legacy 17 槽";
    EXPECT_DOUBLE_EQ(cfg.playout_startup_target_ms, 0.0);
    EXPECT_EQ(cfg.playout_startup_target_slots, 0u) << "explicit 0 必须压掉 legacy 3 槽";
    EXPECT_DOUBLE_EQ(cfg.playout_fixed_target_ms, 0.0);
    EXPECT_TRUE(cfg.playout_adaptive_target) << "explicit 0 必须压掉 legacy fixed 布尔";
    EXPECT_DOUBLE_EQ(cfg.playout_floor_target_ms, 0.0);
    EXPECT_DOUBLE_EQ(cfg.playout_stall_peak_cap_ms, 0.0);
    EXPECT_DOUBLE_EQ(cfg.playout_stall_peak_cap_slots, -1.0);
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_playout_stall_cap_ms(cfg, 5.0), 0.0)
        << "0 = 关闭 stall 峰值项，不能回退 legacy 12 槽";
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_peak_decay_ms_per_sec, 0.0)
        << "0 = 峰值永久保持";
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_ms, 0.0);
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_packets,
        aqua::config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS);
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_estimator_stall_threshold_ms(cfg, 5.0), 0.0)
        << "0 = 关检测，不能回退 legacy 包周期";

    // capacity=0 是非法值（不是"默认"哨兵）：create 只做封装校验，Core 在
    // start() 前拒绝。其余显式 0 是合法语义（off/permanent/disabled）。
    EXPECT_TRUE(aqua::runtime::validate_client_playout_config(cfg).has_value());
}

TEST(AquaCapiTest, MsConfigFiniteAndRangeValidationIsDelegatedToCore)
{
    const auto legacy = make_config("127.0.0.1", 59999);
    const auto validate = [&legacy](const aqua_client_ms_config_t& ms) {
        return aqua::runtime::validate_client_playout_config(build_config(legacy, &ms));
    };
    const auto expect_rejected = [&validate](const aqua_client_ms_config_t& ms,
                                     const char* needle) {
        const auto error = validate(ms);
        ASSERT_TRUE(error.has_value());
        if (error.has_value()) {
            EXPECT_NE(error->find(needle), std::string::npos) << *error;
        }
    };
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();

    auto ms = make_ms_config();
    ms.present = AQUA_MS_CAPACITY;
    ms.playout_capacity_ms = 0.0;
    expect_rejected(ms, "playout_capacity_ms must be > 0");
    ms.playout_capacity_ms = nan;
    expect_rejected(ms, "playout_capacity_ms must be a finite number");
    ms.playout_capacity_ms = inf;
    expect_rejected(ms, "playout_capacity_ms must be a finite number");

    ms = make_ms_config();
    ms.present = AQUA_MS_STARTUP_TARGET;
    ms.playout_startup_target_ms = -1.0;
    expect_rejected(ms, "playout_startup_target_ms must be >= 0");
    ms.playout_startup_target_ms = nan;
    expect_rejected(ms, "playout_startup_target_ms must be a finite number");

    ms = make_ms_config();
    ms.present = AQUA_MS_FIXED_TARGET;
    ms.playout_fixed_target_ms = -1.0;
    expect_rejected(ms, "playout_fixed_target_ms must be >= 0");
    ms.playout_fixed_target_ms = nan;
    expect_rejected(ms, "playout_fixed_target_ms must be a finite number");
    ms.playout_fixed_target_ms = 95.0; // 默认 T_max = 110 - 20 = 90ms
    expect_rejected(ms, "strictly less than T_max");

    ms = make_ms_config();
    ms.present = AQUA_MS_FLOOR_TARGET;
    ms.playout_floor_target_ms = -1.0;
    expect_rejected(ms, "playout_floor_target_ms must be >= 0 (0 = off)");
    ms.playout_floor_target_ms = inf;
    expect_rejected(ms, "playout_floor_target_ms must be a finite number");
    ms.playout_floor_target_ms = 95.0;
    expect_rejected(ms, "strictly less than T_max");

    ms = make_ms_config();
    ms.present = AQUA_MS_STALL_PEAK_CAP;
    ms.playout_stall_peak_cap_ms = nan;
    expect_rejected(ms, "playout_stall_peak_cap_ms must be a finite number");

    ms = make_ms_config();
    ms.present = AQUA_MS_STALL_DECAY;
    ms.estimator_stall_peak_decay_ms_per_sec = inf;
    expect_rejected(ms, "estimator_stall_peak_decay_ms_per_sec must be a finite number");

    ms = make_ms_config();
    ms.present = AQUA_MS_STALL_THRESHOLD;
    ms.estimator_stall_threshold_ms = nan;
    expect_rejected(ms, "estimator_stall_threshold_ms must be a finite number");

    // fixed 与 floor 同时 >0：固定模式根本不评估 floor，必须拒绝而不是静默忽略。
    ms = make_ms_config();
    ms.present = AQUA_MS_FIXED_TARGET | AQUA_MS_FLOOR_TARGET;
    ms.playout_fixed_target_ms = 50.0;
    ms.playout_floor_target_ms = 25.0;
    expect_rejected(ms, "playout_floor_target_ms must be 0 when the fixed target is active");

    // 合法组合与合法哨兵不能被误拒：fixed=20+floor=0；以及 fixed=0+floor=25、
    // stall cap 默认、decay 默认、threshold=0（关检测）。
    ms = make_ms_config();
    ms.present = AQUA_MS_ALL;
    ms.playout_capacity_ms = 110.0;
    ms.playout_startup_target_ms = 11.0;
    ms.playout_fixed_target_ms = 20.0;
    ms.playout_floor_target_ms = 0.0;
    ms.playout_stall_peak_cap_ms = 44.0;
    ms.estimator_stall_peak_decay_ms_per_sec = 20.0;
    ms.estimator_stall_threshold_ms = -1.0;
    EXPECT_FALSE(validate(ms).has_value());

    ms.playout_fixed_target_ms = 0.0;
    ms.playout_floor_target_ms = 25.0;
    ms.playout_stall_peak_cap_ms = -1.0;
    ms.estimator_stall_peak_decay_ms_per_sec = -1.0;
    ms.estimator_stall_threshold_ms = 0.0;
    EXPECT_FALSE(validate(ms).has_value());
}

TEST(AquaCapiTest, CreateExDefersNumericValidationToCoreStart)
{
    // 封装合法但数值非法（capacity=0）：create_ex 接受并建立 Created 句柄；
    // start() 在碰设备/网络之前由 Core 拒绝 → START_FAILED + Stopped。
    auto cfg = make_config("127.0.0.1", 59999);
    auto ms = make_ms_config();
    ms.present = AQUA_MS_CAPACITY;
    ms.playout_capacity_ms = 0.0;

    aqua_client_t* client = aqua_client_create_ex(&cfg, &ms);
    ASSERT_NE(client, nullptr) << "数值校验归 Core，create_ex 只校验 v2 封装";
    EXPECT_EQ(aqua_client_start(client), AQUA_ERR_START_FAILED);
    EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_STOPPED);
    aqua_client_destroy(client);
}

// ---- JNI v2：DoubleArray 毫秒负载 → aqua_client_ms_config_t（Android nativeCreateV2）----
//
// 这组用例覆盖 aqua_jni.cpp 的**唯一**数据映射逻辑：数组布局校验（长度/版本/
// present）与七字段装配。JNI 本身只在 Android 编译，host 无法调用 external
// function；把映射放在 aqua_capi_jni_config.h 后，生产路径与测试是同一份实现。

namespace {

using aqua::capi::detail::kMsPayloadSize;
using aqua::capi::detail::MsPayloadCheck;
using aqua::capi::detail::parse_ms_payload;

// Android AquaClient 实际发送的默认负载：[version, present, capacity, startup,
// fixed, floor, stall_cap, stall_decay, stall_threshold]。
std::array<double, kMsPayloadSize> make_ms_payload(double capacity_ms,
    double startup_ms, double stall_cap_ms, double stall_decay_ms_per_sec,
    double stall_threshold_ms)
{
    return {
        static_cast<double>(AQUA_CAPI_ABI_VERSION),
        static_cast<double>(AQUA_MS_ALL),
        capacity_ms,
        startup_ms,
        0.0, // fixed：0 = 自适应
        0.0, // floor：Android 不暴露
        stall_cap_ms,
        stall_decay_ms_per_sec,
        stall_threshold_ms,
    };
}

} // namespace

TEST(AquaCapiTest, JniMsPayloadMapsAllSevenFields)
{
    const auto payload = make_ms_payload(110.0, 11.0, 44.0, 20.0, -1.0);
    aqua_client_ms_config_t ms { };
    ASSERT_EQ(parse_ms_payload(payload.data(), payload.size(), ms), MsPayloadCheck::Ok);

    // 封装：尺寸/版本/位图/保留位由 JNI 侧填好，Kotlin 不构造 C 结构体。
    EXPECT_EQ(ms.struct_size, sizeof(aqua_client_ms_config_t));
    EXPECT_EQ(ms.abi_version, AQUA_CAPI_ABI_VERSION);
    EXPECT_EQ(ms.present, static_cast<uint32_t>(AQUA_MS_ALL));
    EXPECT_EQ(ms.reserved, 0u);
    EXPECT_DOUBLE_EQ(ms.playout_capacity_ms, 110.0);
    EXPECT_DOUBLE_EQ(ms.playout_startup_target_ms, 11.0);
    EXPECT_DOUBLE_EQ(ms.playout_fixed_target_ms, 0.0);
    EXPECT_DOUBLE_EQ(ms.playout_floor_target_ms, 0.0);
    EXPECT_DOUBLE_EQ(ms.playout_stall_peak_cap_ms, 44.0);
    EXPECT_DOUBLE_EQ(ms.estimator_stall_peak_decay_ms_per_sec, 20.0);
    EXPECT_DOUBLE_EQ(ms.estimator_stall_threshold_ms, -1.0);

    // 装配后的 client 配置：毫秒字段直落 Core，legacy 槽/包周期字段不参与。
    const auto legacy = make_populated_legacy_config();
    const auto cfg = build_config(legacy, &ms);
    EXPECT_DOUBLE_EQ(cfg.playout_capacity_ms, 110.0);
    EXPECT_EQ(cfg.playout_capacity_slots, 0u);
    EXPECT_DOUBLE_EQ(cfg.playout_startup_target_ms, 11.0);
    EXPECT_EQ(cfg.playout_startup_target_slots, 0u);
    EXPECT_TRUE(cfg.playout_adaptive_target);
    EXPECT_DOUBLE_EQ(cfg.playout_fixed_target_ms, 0.0);
    EXPECT_DOUBLE_EQ(cfg.playout_stall_peak_cap_ms, 44.0);
    EXPECT_DOUBLE_EQ(cfg.playout_stall_peak_cap_slots, -1.0);
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_peak_decay_ms_per_sec, 20.0);
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_ms, -1.0);
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_packets,
        aqua::config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS);
    EXPECT_FALSE(aqua::runtime::validate_client_playout_config(cfg).has_value());

    // 同一份装配结果经 create_ex 建立句柄；数值合法则 start 会走到网络（这里用
    // 无人监听端口验证它至少不是"配置被拒"的失败路径）。
    auto base = make_config("127.0.0.1", 59999);
    aqua_client_t* client = aqua_client_create_ex(&base, &ms);
    ASSERT_NE(client, nullptr);
    EXPECT_EQ(aqua_client_get_state(client), AQUA_STATE_CREATED);
    aqua_client_destroy(client);
}

TEST(AquaCapiTest, JniMsPayloadRejectsMalformedArray)
{
    const auto good = make_ms_payload(110.0, 11.0, 44.0, 20.0, -1.0);
    const aqua_client_ms_config_t sentinel {
        .struct_size = 1234U,
        .abi_version = 99U,
        .present = 0xDEADU,
        .reserved = 7U,
        .playout_capacity_ms = -123.0,
        .playout_startup_target_ms = -123.0,
        .playout_fixed_target_ms = -123.0,
        .playout_floor_target_ms = -123.0,
        .playout_stall_peak_cap_ms = -123.0,
        .estimator_stall_peak_decay_ms_per_sec = -123.0,
        .estimator_stall_threshold_ms = -123.0,
    };
    const auto expect_rejected = [&sentinel](const double* values, std::size_t count,
                                  MsPayloadCheck expected) {
        auto out = sentinel;
        EXPECT_EQ(parse_ms_payload(values, count, out), expected);
        // 失败时不得写 out（调用方结构体保持原样）。
        EXPECT_EQ(out.struct_size, sentinel.struct_size);
        EXPECT_EQ(out.present, sentinel.present);
        EXPECT_DOUBLE_EQ(out.playout_capacity_ms, sentinel.playout_capacity_ms);
    };

    // 长度：null / 0 / 8 / 10 都拒绝（JNI doubleArray 的 GetArrayLength 已挡 null，
    // 但 helper 自己也要安全）。
    expect_rejected(nullptr, 0, MsPayloadCheck::WrongLength);
    expect_rejected(good.data(), 0, MsPayloadCheck::WrongLength);
    expect_rejected(good.data(), kMsPayloadSize - 1, MsPayloadCheck::WrongLength);
    expect_rejected(good.data(), kMsPayloadSize + 1, MsPayloadCheck::WrongLength);

    // 版本：旧/新/NaN/小数都拒绝，防止 stale .so 与 Kotlin 负载错配。
    auto payload = good;
    payload[0] = static_cast<double>(AQUA_CAPI_ABI_VERSION) - 1.0;
    expect_rejected(payload.data(), payload.size(), MsPayloadCheck::UnsupportedVersion);
    payload[0] = static_cast<double>(AQUA_CAPI_ABI_VERSION) + 1.0;
    expect_rejected(payload.data(), payload.size(), MsPayloadCheck::UnsupportedVersion);
    payload[0] = std::numeric_limits<double>::quiet_NaN();
    expect_rejected(payload.data(), payload.size(), MsPayloadCheck::UnsupportedVersion);

    // present：NaN / 负数 / 超范围（未知位）/ 小数都拒绝。
    payload = good;
    payload[1] = std::numeric_limits<double>::quiet_NaN();
    expect_rejected(payload.data(), payload.size(), MsPayloadCheck::InvalidPresent);
    payload[1] = -1.0;
    expect_rejected(payload.data(), payload.size(), MsPayloadCheck::InvalidPresent);
    payload[1] = static_cast<double>(AQUA_MS_ALL) + 1.0;
    expect_rejected(payload.data(), payload.size(), MsPayloadCheck::InvalidPresent);
    payload[1] = static_cast<double>(0x80000000u); // 高位 = 未知 present 位
    expect_rejected(payload.data(), payload.size(), MsPayloadCheck::InvalidPresent);
    payload[1] = 1.5;
    expect_rejected(payload.data(), payload.size(), MsPayloadCheck::InvalidPresent);

    // 合法边界：present=0（空位图）与 present=AQUA_MS_ALL 都接受。
    payload = good;
    payload[1] = 0.0;
    aqua_client_ms_config_t empty { };
    ASSERT_EQ(parse_ms_payload(payload.data(), payload.size(), empty), MsPayloadCheck::Ok);
    EXPECT_EQ(empty.present, 0u);
    EXPECT_DOUBLE_EQ(empty.playout_capacity_ms, 0.0);
    EXPECT_DOUBLE_EQ(empty.estimator_stall_threshold_ms, 0.0);
}

TEST(AquaCapiTest, JniMsPayloadReadsOnlyPresentFields)
{
    // 未置位的值字段可以是 NaN/垃圾（aqua_capi.h 契约）：helper 不得读它们。
    auto payload = make_ms_payload(118.0, 0.0, 0.0, 0.0, 0.0);
    const double nan = std::numeric_limits<double>::quiet_NaN();
    payload[1] = static_cast<double>(AQUA_MS_CAPACITY); // 只置 capacity
    payload[3] = nan; // startup
    payload[4] = nan; // fixed
    payload[5] = nan; // floor
    payload[6] = nan; // stall cap
    payload[7] = nan; // stall decay
    payload[8] = nan; // stall threshold

    aqua_client_ms_config_t ms { };
    ASSERT_EQ(parse_ms_payload(payload.data(), payload.size(), ms), MsPayloadCheck::Ok);
    EXPECT_EQ(ms.present, static_cast<uint32_t>(AQUA_MS_CAPACITY));
    EXPECT_DOUBLE_EQ(ms.playout_capacity_ms, 118.0);
    EXPECT_DOUBLE_EQ(ms.playout_startup_target_ms, 0.0);
    EXPECT_DOUBLE_EQ(ms.playout_fixed_target_ms, 0.0);
    EXPECT_DOUBLE_EQ(ms.playout_floor_target_ms, 0.0);
    EXPECT_DOUBLE_EQ(ms.playout_stall_peak_cap_ms, 0.0);
    EXPECT_DOUBLE_EQ(ms.estimator_stall_peak_decay_ms_per_sec, 0.0);
    EXPECT_DOUBLE_EQ(ms.estimator_stall_threshold_ms, 0.0);

    // 只置 capacity 时其余轴仍走 legacy 映射（未置位 = 不覆盖）。
    const auto legacy = make_populated_legacy_config();
    const auto cfg = build_config(legacy, &ms);
    EXPECT_DOUBLE_EQ(cfg.playout_capacity_ms, 118.0);
    EXPECT_EQ(cfg.playout_capacity_slots, 0u);
    EXPECT_EQ(cfg.playout_startup_target_slots, 3u) << "未置位必须保留 legacy 起步槽";
    EXPECT_FALSE(cfg.playout_adaptive_target) << "未置位必须保留 legacy fixed 布尔";
    EXPECT_DOUBLE_EQ(cfg.playout_stall_peak_cap_slots, 12.0)
        << "未置位必须保留 legacy stall 槽";
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_packets, 7.0);
}

TEST(AquaCapiTest, JniMsPayloadThresholdAutoDoesNotBecomePackets)
{
    // Android 预设全部把断流门槛写成 auto（-1）。它必须压掉 legacy 包周期字段
    // 并保持 auto；把旧 "5 个包" 换算成 18.2ms 是错误迁移。
    const auto payload = make_ms_payload(110.0, 11.0, 44.0, 20.0, -1.0);
    aqua_client_ms_config_t ms { };
    ASSERT_EQ(parse_ms_payload(payload.data(), payload.size(), ms), MsPayloadCheck::Ok);

    const auto cfg = build_config(make_populated_legacy_config(), &ms);
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_ms, -1.0);
    EXPECT_DOUBLE_EQ(cfg.estimator_stall_threshold_packets,
        aqua::config::ESTIMATOR_DEFAULT_STALL_THRESHOLD_PACKETS)
        << "auto 必须压掉 legacy 7.0 包周期，而不是换算成毫秒";
    // auto 的解析结果：max(5 × packet_ms, 15ms)——5ms 包下是 25ms，不是 18.2ms。
    EXPECT_DOUBLE_EQ(aqua::runtime::resolve_estimator_stall_threshold_ms(cfg, 5.0), 25.0);
}
