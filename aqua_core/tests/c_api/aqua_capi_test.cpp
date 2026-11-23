// C API host 冒烟测试：不依赖真 server / 真音频设备。
// 覆盖：版本/枚举名查询、参数校验、生命周期状态机（Created → START_FAILED →
// Stopped）、诊断快照与连接结果的契约。

#include "aqua/c_api/aqua_capi.h"

#include <gtest/gtest.h>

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
