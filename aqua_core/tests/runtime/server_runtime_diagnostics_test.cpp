#include "aqua/runtime/server_runtime.h"

#include "support/runtime_test_access.h"

#include <asio.hpp>
#include <gtest/gtest.h>

#include <cstddef>
#include <span>
#include <vector>

namespace {

using aqua::runtime::ServerRuntimeTestAccess;

aqua::runtime::ServerRuntimeConfig make_valid_config()
{
    aqua::runtime::ServerRuntimeConfig cfg;
    cfg.format = aqua::audio::AudioFormat { aqua::audio::AudioEncoding::PCM_F32LE, 2, 48000 };
    cfg.packet_frames = 144;
    cfg.ipv4 = "127.0.0.1";
    cfg.udp_port = 50052;
    cfg.tcp_port = 50052;
    return cfg;
}

} // namespace

// 聚合快照的字段契约：构造后未 start（Created 状态）全部为初始零值
// （capture_ 尚未创建，各分组计数为 0）。
TEST(ServerRuntimeDiagnosticsTest, CreatedStateSnapshotIsZeroed)
{
    asio::io_context io;
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, make_valid_config());

    const auto snapshot = runtime->take_diagnostics_snapshot();
    EXPECT_EQ(snapshot.state, aqua::runtime::RuntimeState::Created);
    // 音频错误不进快照（与 ClientDiagnosticsSnapshot 同一契约）：
    // 经 runtime->last_audio_error()/audio_error_epoch() 独立通道读。
    EXPECT_FALSE(snapshot.capture_running);

    EXPECT_EQ(snapshot.capture.audio_events, 0U);
    EXPECT_EQ(snapshot.capture.callbacks, 0U);
    EXPECT_EQ(snapshot.packetizer.input_blocks, 0U);
    EXPECT_EQ(snapshot.packetizer.frames_emitted, 0U);
    EXPECT_EQ(snapshot.capture.resample_dropped_frames, 0U);
    // 未配置采集 SRC：快照字段是未知（active=false），账本 src 段不得写成 0。
    EXPECT_FALSE(snapshot.capture.resample_active);
    EXPECT_DOUBLE_EQ(snapshot.capture.resample_group_delay_ms, 0.0);
    const auto* src = snapshot.ledger.find("src");
    ASSERT_NE(src, nullptr);
    EXPECT_FALSE(src->known);
    EXPECT_FALSE(src->counted);
    EXPECT_DOUBLE_EQ(snapshot.ledger.sum_ms(), 0.0);
    EXPECT_EQ(snapshot.ring.written_frames, 0U);
    EXPECT_DOUBLE_EQ(snapshot.ring.backlog_ms, 0.0);
    EXPECT_EQ(snapshot.dispatcher.frames_encoded, 0U);
    // Created 状态：未 start ⇒ 两族都未绑定（served 全 false），逐族与合计统计全零。
    EXPECT_FALSE(snapshot.net.transport.served_v4);
    EXPECT_FALSE(snapshot.net.transport.served_v6);
    EXPECT_EQ(snapshot.net.transport.total().rx_packets, 0U);
    EXPECT_EQ(snapshot.net.transport.v4.rx_packets, 0U);
    EXPECT_EQ(snapshot.net.transport.v6.rx_packets, 0U);
    EXPECT_EQ(snapshot.net.heartbeat_received, 0U);
    EXPECT_EQ(snapshot.session.active, std::size_t { 0 });
    EXPECT_EQ(snapshot.session.created, 0U);

    // 音频契约在构造阶段已解析（格式来自 cfg.format）。
    EXPECT_EQ(snapshot.audio_format, *make_valid_config().format);
    EXPECT_EQ(snapshot.frame_count, 144U);
    EXPECT_FALSE(snapshot.allow_pcm_connection) << "未 start 前没有实际协商能力";
    EXPECT_FALSE(snapshot.allow_opus_connection);
}

TEST(ServerRuntimeDiagnosticsTest, ResampleDroppedFramesAreCountedAndPublished)
{
    asio::io_context io;
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, make_valid_config());

    constexpr std::size_t frame_bytes = 8; // stereo F32
    std::vector<std::byte> input(100 * frame_bytes);
    const auto full = std::span<const std::byte>(input);
    const auto partial = full.first(40 * frame_bytes);

    ServerRuntimeTestAccess::record_resample_progress(*runtime, full, frame_bytes, { 100, 100 });
    EXPECT_EQ(runtime->take_diagnostics_snapshot().capture.resample_dropped_frames, 0U);

    ServerRuntimeTestAccess::record_resample_progress(*runtime, partial, frame_bytes, { 40, 100 });
    EXPECT_EQ(runtime->take_diagnostics_snapshot().capture.resample_dropped_frames, 0U);

    ServerRuntimeTestAccess::record_resample_progress(*runtime, full, frame_bytes, { 40, 100 });
    EXPECT_EQ(runtime->take_diagnostics_snapshot().capture.resample_dropped_frames, 60U);

    ServerRuntimeTestAccess::record_resample_progress(*runtime, full, frame_bytes, { 100, 100 });
    ServerRuntimeTestAccess::record_resample_progress(*runtime, full, frame_bytes, { 0, 100 });
    EXPECT_EQ(runtime->take_diagnostics_snapshot().capture.resample_dropped_frames, 160U);
}

// 采集侧 SRC 配置后：快照显式暴露群延迟，账本 src 段变为已知且计入求和；
// 它与 ep/blk 的未知状态互相独立（这里 ep/blk 仍未知，sum 只含 src）。
TEST(ServerRuntimeDiagnosticsTest, LedgerSrcStageKnownWhenResamplerActive)
{
    asio::io_context io;
    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, make_valid_config());

    const aqua::audio::SampleRateConverterConfig conv_cfg {
        .input_rate = 44100,
        .output_rate = 48000,
        .channels = 2,
        .encoding = aqua::audio::AudioEncoding::PCM_F32LE,
        .quality = 5,
    };
    auto resampler = aqua::audio::SampleRateConverter::create(conv_cfg);
    ASSERT_TRUE(resampler.has_value());
    const double expected_delay = (*resampler)->latency_ms();
    ASSERT_GT(expected_delay, 0.0);
    ServerRuntimeTestAccess::set_resampler(*runtime, std::move(*resampler));

    const auto snapshot = runtime->take_diagnostics_snapshot();
    EXPECT_TRUE(snapshot.capture.resample_active);
    EXPECT_DOUBLE_EQ(snapshot.capture.resample_group_delay_ms, expected_delay);

    const auto* src = snapshot.ledger.find("src");
    ASSERT_NE(src, nullptr);
    EXPECT_TRUE(src->known);
    EXPECT_TRUE(src->counted);
    EXPECT_DOUBLE_EQ(src->ms, expected_delay);

    // ep/blk 仍为未知（不参与 sum），src 是唯一已知段。
    const auto* ep = snapshot.ledger.find("ep");
    ASSERT_NE(ep, nullptr);
    EXPECT_FALSE(ep->known);
    const auto* blk = snapshot.ledger.find("blk");
    ASSERT_NE(blk, nullptr);
    EXPECT_FALSE(blk->known);
    EXPECT_DOUBLE_EQ(snapshot.ledger.sum_ms(), expected_delay);
    EXPECT_FALSE(snapshot.ledger.total_measured());
    EXPECT_DOUBLE_EQ(snapshot.ledger.total_ms(), snapshot.ledger.sum_ms());
}

// 启动失败（绑定地址非法）后：快照状态与 state() 一致（Stopped），
// 查询不产生崩溃或异常。
TEST(ServerRuntimeDiagnosticsTest, SnapshotReflectsFailedStartState)
{
    asio::io_context io;
    auto cfg = make_valid_config();
    cfg.ipv4 = "not-an-ip";

    auto runtime = std::make_shared<aqua::runtime::ServerRuntime>(io, cfg);
    EXPECT_FALSE(runtime->start());

    const auto snapshot = runtime->take_diagnostics_snapshot();
    EXPECT_EQ(snapshot.state, aqua::runtime::RuntimeState::Stopped);
    EXPECT_EQ(snapshot.state, runtime->state());
    EXPECT_FALSE(snapshot.capture_running);
}
