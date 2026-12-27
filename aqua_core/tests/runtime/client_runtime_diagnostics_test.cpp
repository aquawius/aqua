#include "aqua/runtime/client_runtime.h"

#include "aqua/audio/playback/audio_playback.h"
#include "aqua/audio/playback/playback_manager.h"

#include "support/runtime_test_access.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <expected>
#include <memory>

namespace {

using aqua::runtime::ClientRuntimeTestAccess;

// 最小回放后端桩：只回读 stream_info（诊断快照的 engine_resampling 来源）。
class StubPlayback final : public aqua::audio::AudioPlayback {
public:
    explicit StubPlayback(bool engine_resampling)
    {
        info_.engine_resampling = engine_resampling;
    }

    std::expected<void, aqua::audio::AudioError> start(const aqua::audio::AudioPlaybackConfig&,
        aqua::audio::AudioPlaybackCallback,
        aqua::audio::AudioPlaybackEventCallback) noexcept override
    {
        return { };
    }

    [[nodiscard]] bool is_running() const noexcept override { return false; }

    [[nodiscard]] aqua::audio::StreamGeneration generation() const noexcept override
    {
        return aqua::audio::kNoStreamGeneration;
    }

    [[nodiscard]] aqua::audio::AudioStreamInfo stream_info() const noexcept override
    {
        return info_;
    }

    void stop() noexcept override { }

private:
    aqua::audio::AudioStreamInfo info_;
};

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

// 客户端账本：仅当 engine_resampling=true（端点混音格式 ≠ 请求格式，系统 SRC
// 在线路里）时追加未知段 os_src；false 时不出现。未知段不计入 sum，tot=sum
// 且 total_measured=false，C API 固定 7 字段不受影响。
TEST(ClientRuntimeDiagnosticsTest, LedgerMarksOsSrcUnknownOnlyWhenEngineResampling)
{
    asio::io_context plain_io;
    aqua::runtime::ClientRuntime plain(plain_io, make_valid_config());
    ClientRuntimeTestAccess::set_active_playback(plain,
        std::make_unique<aqua::audio::PlaybackManager>(
            std::make_unique<StubPlayback>(false), nullptr));
    const auto plain_snap = plain.take_diagnostics_snapshot();
    EXPECT_FALSE(plain_snap.stream_ex.engine_resampling);
    EXPECT_EQ(plain_snap.ledger.find("os_src"), nullptr);
    EXPECT_FALSE(plain_snap.ledger.total_measured());

    asio::io_context src_io;
    aqua::runtime::ClientRuntime src(src_io, make_valid_config());
    ClientRuntimeTestAccess::set_active_playback(src,
        std::make_unique<aqua::audio::PlaybackManager>(
            std::make_unique<StubPlayback>(true), nullptr));
    const auto src_snap = src.take_diagnostics_snapshot();
    EXPECT_TRUE(src_snap.stream_ex.engine_resampling);
    const auto* os_src = src_snap.ledger.find("os_src");
    ASSERT_NE(os_src, nullptr);
    EXPECT_FALSE(os_src->known);
    EXPECT_FALSE(os_src->counted);
    // 未知段不参与求和：sum/tot 与无 SRC 情形一致，且仍无独立总延迟测量。
    EXPECT_FALSE(src_snap.ledger.total_measured());
    EXPECT_DOUBLE_EQ(src_snap.ledger.sum_ms(), plain_snap.ledger.sum_ms());
    EXPECT_DOUBLE_EQ(src_snap.ledger.total_ms(), src_snap.ledger.sum_ms());
    EXPECT_DOUBLE_EQ(src_snap.ledger.unaccounted_ms(), 0.0);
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
