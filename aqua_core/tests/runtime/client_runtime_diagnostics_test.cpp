#include "aqua/runtime/client_runtime.h"

#include "support/runtime_test_access.h"

#include <asio.hpp>
#include <gtest/gtest.h>

namespace {

using aqua::runtime::ClientRuntimeTestAccess;

aqua::runtime::ClientRuntimeConfig make_valid_config()
{
    aqua::runtime::ClientRuntimeConfig cfg;
    cfg.server_ip = "127.0.0.1";
    cfg.server_port = 50052;
    cfg.client_name = "test-client";
    return cfg;
}

} // namespace

// 聚合快照的字段契约：Created 状态下全部为初始零值（播放窗口尚未创建，
// capacity/used 为 0 而不是配置值）。
TEST(ClientRuntimeDiagnosticsTest, CreatedStateSnapshotIsZeroed)
{
    asio::io_context io;
    aqua::runtime::ClientRuntime runtime(io, make_valid_config());

    const auto snapshot = runtime.take_diagnostics_snapshot();
    EXPECT_EQ(snapshot.state, aqua::runtime::RuntimeState::Created);
    // 音频错误不在快照内（独立错误通道）；此处校验通道初值。
    EXPECT_EQ(runtime.last_audio_error(), aqua::audio::AudioError::None);
    EXPECT_EQ(runtime.audio_error_epoch(), 0U);
    EXPECT_FALSE(snapshot.playback_running);
    // 本地播放的平行状态维度：未启动 → Inactive。
    EXPECT_EQ(snapshot.playback_state, aqua::audio::PlaybackState::Inactive);

    EXPECT_EQ(snapshot.net.heartbeat_ack_count, 0U);
    EXPECT_EQ(snapshot.net.heartbeat_ack_misses, 0U);
    // 尚未收到任何 ACK：age 为负哨兵（UdpClient 约定）。
    EXPECT_LT(snapshot.net.heartbeat_ack_age_ms, 0);
    EXPECT_FALSE(snapshot.net.heartbeat_failed);
    EXPECT_EQ(snapshot.net.heartbeat_handshake_send_attempts, 0U);
    EXPECT_EQ(snapshot.net.heartbeat_ack_miss_events, 0U);
    EXPECT_EQ(snapshot.net.transport.rx_packets, 0U);
    EXPECT_EQ(snapshot.net.transport.tx_packets, 0U);
    EXPECT_EQ(snapshot.net.audio_frames_accepted, 0U);
    EXPECT_EQ(snapshot.net.malformed_datagrams, 0U);

    EXPECT_FALSE(snapshot.playout.enabled);
    EXPECT_EQ(snapshot.playout.capacity_slots, 0U);
    EXPECT_EQ(snapshot.playout.pull_frames, 0U);
    EXPECT_DOUBLE_EQ(snapshot.playout.lead_ms, 0.0);

    EXPECT_EQ(snapshot.playback.pull_calls, 0U);
    EXPECT_EQ(snapshot.playback.pull_frames, 0U);
    EXPECT_EQ(snapshot.playback.pull_silence_frames, 0U);

    // 输出流参数：未 start → backend=None 全零。
    EXPECT_EQ(snapshot.stream.backend, aqua::audio::AudioStreamInfo::Backend::None);
    EXPECT_EQ(snapshot.stream.sample_rate, 0U);
    EXPECT_EQ(snapshot.stream.frames_per_burst, 0U);
    EXPECT_EQ(snapshot.stream.buffer_capacity_frames, 0U);
}

// 启动失败（server 不可达）后：快照状态与 state() 一致（Stopped），
// 查询不产生崩溃或异常。
TEST(ClientRuntimeDiagnosticsTest, SnapshotReflectsFailedStartState)
{
    asio::io_context io;
    auto cfg = make_valid_config();
    cfg.server_ip = "not-an-ip";

    aqua::runtime::ClientRuntime runtime(io, cfg);
    EXPECT_FALSE(runtime.start());

    const auto snapshot = runtime.take_diagnostics_snapshot();
    EXPECT_EQ(snapshot.state, aqua::runtime::RuntimeState::Stopped);
    EXPECT_EQ(snapshot.state, runtime.state());
    EXPECT_FALSE(snapshot.playback_running);
    // 启动失败（playback 未启动）→ Inactive。
    EXPECT_EQ(snapshot.playback_state, aqua::audio::PlaybackState::Inactive);
}

TEST(ClientRuntimeDiagnosticsTest, PlayoutAgeP99UsesNearestRankForSmallSamples)
{
    asio::io_context single_io;
    aqua::runtime::ClientRuntime single(single_io, make_valid_config());
    ClientRuntimeTestAccess::accumulate_playout_age(single, 50'000'000);
    EXPECT_DOUBLE_EQ(ClientRuntimeTestAccess::playout_age_p99_ms(single), 50.5);

    asio::io_context ranked_io;
    aqua::runtime::ClientRuntime ranked(ranked_io, make_valid_config());
    for (int i = 0; i < 99; ++i) {
        ClientRuntimeTestAccess::accumulate_playout_age(ranked, 1'000'000);
    }
    ClientRuntimeTestAccess::accumulate_playout_age(ranked, 50'000'000);
    ClientRuntimeTestAccess::accumulate_playout_age(ranked, 50'000'000);
    EXPECT_DOUBLE_EQ(ClientRuntimeTestAccess::playout_age_p99_ms(ranked), 50.5);
}

// 错误驱动恢复在非 Running 状态为 no-op：不崩溃、不改变状态。
// 实际 restart 事务由 manager 级测试覆盖，
// 见 tests/audio/playback_manager_test.cpp。
TEST(ClientRuntimeDiagnosticsTest, ServicePlaybackRecoveryNoOpWhenNotRunning)
{
    asio::io_context io;
    aqua::runtime::ClientRuntime runtime(io, make_valid_config());

    runtime.service_playback_recovery();
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Created);
    EXPECT_EQ(runtime.playback_state(), aqua::audio::PlaybackState::Inactive);
}
