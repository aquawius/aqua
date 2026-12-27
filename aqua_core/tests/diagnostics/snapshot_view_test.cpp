// snapshot_view 冒烟测试：用真实的快照（值初始化）驱动 ServerSnapshotView /
// ClientSnapshotView 的每一个模块渲染方法，确认它们都产出紧凑的 "k=v k=v ..." 内容，
// 且每个块以预期的领先键开头。这等价于 server_main / client_main 里注册给
// SnapshotLine 的 lambda 所产出的内容（外层 module{...} 由 SnapshotLine 加）。
//
// 读法见 doc/diagnostics.md §1。

#include "aqua/audio/capture/audio_capture_config.h"
#include "aqua/diagnostics/snapshot_view.h"

#include <gtest/gtest.h>

#include <algorithm>

#include <string>

namespace {

using aqua::audio::AudioCaptureSource;
using aqua::diagnostics::ClientDiagnosticsSnapshot;
using aqua::diagnostics::ClientSnapshotView;
using aqua::diagnostics::ServerDiagnosticsSnapshot;
using aqua::diagnostics::ServerSnapshotView;

// 断言渲染结果非空，且以预期的前缀（领先键）开头。
void ExpectBlock(const std::string& rendered, std::string_view prefix)
{
    ASSERT_FALSE(rendered.empty()) << "render returned empty for prefix " << prefix;
    EXPECT_EQ(rendered.substr(0, prefix.size()), prefix)
        << "rendered block: " << rendered;
}

TEST(SnapshotViewServerTest, AllModuleBlocksRenderCompact)
{
    ServerDiagnosticsSnapshot s { };
    ServerSnapshotView view(AudioCaptureSource::INPUT_DEVICE);

    ExpectBlock(view.render_state(s, 1234), "state=");
    // 错误名由调用方从错误通道取（快照不携带，与客户端 render_playback 同形）。
    ExpectBlock(view.render_audio(s, "None"), "capture_running=");
    EXPECT_NE(view.render_audio(s, "None").find("codec=pcm"), std::string::npos);
    EXPECT_NE(view.render_audio(s, "None").find("capture_fmt="), std::string::npos);
    EXPECT_NE(view.render_audio(s, "None").find("allow_pcm=false"), std::string::npos);
    EXPECT_NE(view.render_audio(s, "None").find("allow_opus=false"), std::string::npos);
    EXPECT_NE(view.render_audio(s, "DeviceDisconnected").find("err=DeviceDisconnected"),
        std::string::npos);
    ExpectBlock(view.render_capture(s), "audio_events=");
    ExpectBlock(view.render_packetizer(s), "input_blocks=");
    ExpectBlock(view.render_ring(s), "backlog_ms=");
    ExpectBlock(view.render_dispatcher(s), "frames_encoded=");
    // net 块以逐族 "served=" 开头（先说明本实例在服务哪几族），合计速率仍在同一行。
    const auto net_block = view.render_net(s);
    ExpectBlock(net_block, "served=");
    EXPECT_NE(net_block.find("rx_pkts="), std::string::npos);
    ExpectBlock(view.render_sessions(s), "active=");
}

TEST(SnapshotViewClientTest, AllModuleBlocksRenderCompact)
{
    ClientDiagnosticsSnapshot s { };
    ClientSnapshotView view;

    ExpectBlock(view.render_state(s), "state=");
    // served 排在最前（与 ServerSnapshotView::render_net 同一首字段）：
    // 先说清本实例在服务哪一族，再看计数。
    ExpectBlock(view.render_net(s), "served=");
    // enabled 排在最前（读任何"年龄"类指标前必须先看它）。
    ExpectBlock(view.render_playout(s), "enabled=");
    ExpectBlock(view.render_playback(s, "None"), "running=");
    ExpectBlock(view.render_stream(s), "backend=");
}

TEST(SnapshotViewServerTest, NetBlockShowsPerFamilyDetailOnlyWhenBothFamiliesServed)
{
    ServerDiagnosticsSnapshot s { };
    ServerSnapshotView view(AudioCaptureSource::INPUT_DEVICE);

    // 单族：合计就等于那一族，逐族字段不展开（展开只是噪声）。
    s.net.transport.served_v4 = true;
    s.net.transport.v4.rx_packets = 11;
    auto block = view.render_net(s);
    EXPECT_NE(block.find("served=v4 "), std::string::npos);
    EXPECT_EQ(block.find("v4_rx_pkts="), std::string::npos);

    // 双族：展开逐族 rx/tx —— "哪一族零收包"必须能一眼看见。
    s.net.transport.served_v6 = true;
    s.net.transport.v6.rx_packets = 7;
    block = view.render_net(s);
    EXPECT_NE(block.find("served=v4+v6 "), std::string::npos);
    EXPECT_NE(block.find("v4_rx_pkts="), std::string::npos);
    EXPECT_NE(block.find("v6_rx_pkts="), std::string::npos);
}

TEST(SnapshotViewServerTest, StateBlockIncludesUdpPort)
{
    ServerDiagnosticsSnapshot s { };
    ServerSnapshotView view(AudioCaptureSource::OUTPUT_LOOPBACK);
    const std::string rendered = view.render_state(s, 9000);
    // udp 端口应出现在 state 块内。
    EXPECT_NE(rendered.find("udp_port=9000"), std::string::npos);
}

TEST(SnapshotViewDiagnosticFormatTest, ClientAndServerStateRenderSchemaV1)
{
    ClientDiagnosticsSnapshot client { };
    ClientSnapshotView client_view;
    EXPECT_NE(client_view.render_state(client).find("diag_format=2"), std::string::npos);

    ServerDiagnosticsSnapshot server { };
    ServerSnapshotView server_view(AudioCaptureSource::OUTPUT_LOOPBACK);
    EXPECT_NE(server_view.render_state(server, 50000).find("diag_format=2"), std::string::npos);
}

// capture 1s 行必须渲染时间线空洞（此前只有快照字段，1s 行看不到）：
// timeline_gap_ms = CaptureTimeline 按 QPC 补进时间戳的空洞时长；
// timeline_skipped_frames = 同一事件跳过的采样帧数。与 resume_gap_frames 不同源，不能相加。
// 采集侧 SRC 字段：未配置时群延迟渲染为 —（未知不是 0）；配置后按 3 位小数渲染。
TEST(SnapshotViewServerTest, CaptureBlockRendersResampleGroupDelay)
{
    ServerDiagnosticsSnapshot s { };
    ServerSnapshotView view(AudioCaptureSource::INPUT_DEVICE);
    auto block = view.render_capture(s);
    EXPECT_NE(block.find("resample_active=false resample_group_delay_ms=—"), std::string::npos)
        << block;

    s.capture.resample_active = true;
    s.capture.resample_group_delay_ms = 1.234;
    block = view.render_capture(s);
    EXPECT_NE(block.find("resample_active=true resample_group_delay_ms=1.234"), std::string::npos)
        << block;
}

// 账本渲染：未埋点段（add_unknown）渲染为 — 且不计入 sum；已知段正常求和。
TEST(SnapshotViewServerTest, LedgerRendersSrcStageUnknownAndKnown)
{
    ServerDiagnosticsSnapshot s { };
    ServerSnapshotView view(AudioCaptureSource::INPUT_DEVICE);
    s.ledger.add("ep", 4.0);
    s.ledger.add_unknown("src");
    const auto unknown_block = view.render_ledger(s);
    EXPECT_NE(unknown_block.find("src_ms*=—"), std::string::npos) << unknown_block;
    EXPECT_NE(unknown_block.find("sum_ms=4.00"), std::string::npos) << unknown_block;

    s.ledger.clear();
    s.ledger.add("ep", 4.0);
    s.ledger.add("src", 1.5);
    const auto known_block = view.render_ledger(s);
    EXPECT_NE(known_block.find("src_ms=1.50"), std::string::npos) << known_block;
    EXPECT_NE(known_block.find("sum_ms=5.50"), std::string::npos) << known_block;
}

// 客户端账本：engine_resampling 时追加的 os_src 未知段渲染为 — 且不参与求和。
TEST(SnapshotViewClientTest, LedgerRendersUnknownOsSrcWithoutCounting)
{
    ClientDiagnosticsSnapshot s { };
    ClientSnapshotView view;
    s.ledger.add_info("dec", 1.0);
    s.ledger.add("store", 2.0);
    s.ledger.add("ep", 3.0);
    s.ledger.add_unknown("os_src");
    const auto block = view.render_ledger(s);
    EXPECT_NE(block.find("os_src_ms*=—"), std::string::npos) << block;
    EXPECT_NE(block.find("sum_ms=5.00"), std::string::npos) << block;
}

TEST(SnapshotViewServerTest, CaptureBlockRendersTimelineGaps)
{
    ServerDiagnosticsSnapshot s { };
    s.capture.last_timeline_gap_ms = 23.4;
    s.capture.timeline_skipped_frames = 1123;
    s.capture.resample_dropped_frames = 77;
    ServerSnapshotView view(AudioCaptureSource::INPUT_DEVICE);
    const auto block = view.render_capture(s);
    EXPECT_NE(block.find("timeline_gap_ms=23.4"), std::string::npos) << block;
    EXPECT_NE(block.find("timeline_skipped_frames=1123"), std::string::npos) << block;
    EXPECT_NE(block.find("resample_dropped_frames=77"), std::string::npos) << block;
}

} // namespace
// 播放窗口的计数**渲染格式**是 T/D/R（总计 / 增量 / 每秒速率）。
TEST(SnapshotViewClientTest, PlayoutCountersRenderAsTotals)
{
    aqua::diagnostics::ClientDiagnosticsSnapshot s { };
    s.playout.enabled = true;
    s.playout.missing_slots = 5;
    s.playout.pull_silence_frames = 875;

    ClientSnapshotView view;
    const auto first = view.render_playout(s);
    ASSERT_FALSE(first.empty());
    const auto slashes = std::count(first.begin(), first.end(), '/');
    EXPECT_GE(slashes, 2) << "playout 计数器必须是 T/D/R：" << first;
    EXPECT_NE(first.find("missing_slots=5/"), std::string::npos) << first;

    // 第二次：累计值增长，总计必须 ≥ 第一次（不是归零后重新开始）。
    s.playout.missing_slots = 7;
    const auto second = view.render_playout(s);
    EXPECT_NE(second.find("missing_slots=7/"), std::string::npos) << second;
}

// 播放窗口块必须把"锚定 / 容量 / lead / target / 重锚 / 倍率 / 解码 / 分类计数"
// 全部渲染出来；退役的 marker 计数（恒 0）不再出现——它只会让读者找不存在的信号。
TEST(SnapshotViewClientTest, PlayoutBlockRendersTheWindowState)
{
    aqua::diagnostics::ClientDiagnosticsSnapshot s { };
    s.playout.enabled = true;
    s.playout.anchored = true;
    s.playout.capacity_slots = 55;
    s.playout.packet_ms = 2.0;
    s.playout.lead_slots = 10;
    s.playout.lead_ms = 18.2;
    s.playout.target_slots = 11;
    s.playout.target_ms = 22.0;
    s.playout.epoch = 3;
    s.playout.reanchor_count = 2;
    s.playout.stream_restart_reanchors = 1;
    s.playout.rate_ratio = 1.01;
    s.playout.decode_p99_us = 70.0;
    s.playout.late = 4;
    s.playout.out_of_window = 2;
    s.playout.plc_slots = 3;
    s.playout.fill_slots = 5;
    s.playout.missing_slots = 6;
    s.playout.drop_events = 4;
    s.playout.drop_frames = 1000;
    s.playout.resync_events = 2;
    s.playout.drift_ppm = 2000.0;
    s.playout.drift_valid = true;
    s.playout.bl_ewma_ms = 12.34;
    s.playout.rate_integral = 0.000123;
    s.playout.drift_floor_ms = 18.0;

    ClientSnapshotView view;
    const auto block = view.render_playout(s);
    EXPECT_NE(block.find("enabled=true"), std::string::npos) << block;
    EXPECT_NE(block.find("anchored=true"), std::string::npos) << block;
    EXPECT_NE(block.find("capacity_slots=55"), std::string::npos) << block;
    EXPECT_NE(block.find("lead_slots=10 lead_ms=18.2"), std::string::npos) << block;
    EXPECT_NE(block.find("target_slots=11 target_ms=22.0"), std::string::npos) << block;
    EXPECT_NE(block.find("epoch=3"), std::string::npos) << block;
    EXPECT_NE(block.find("reanchors=2/"), std::string::npos) << block;
    EXPECT_NE(block.find("stream_restart_reanchors=1"), std::string::npos) << block;
    EXPECT_NE(block.find("rate_ratio=1.01000"), std::string::npos) << block;
    EXPECT_NE(block.find("decode_p99_us=70.0"), std::string::npos) << block;
    EXPECT_NE(block.find("late_slots=4/"), std::string::npos) << block;
    EXPECT_NE(block.find("out_of_window_slots=2/"), std::string::npos) << block;
    EXPECT_NE(block.find("plc_slots=3/"), std::string::npos) << block;
    EXPECT_NE(block.find("fill_slots=5/"), std::string::npos) << block;
    // 状态机恢复计数（与 reanchors 同口径渲染）。
    EXPECT_NE(block.find("drop_events=4"), std::string::npos) << block;
    EXPECT_NE(block.find("drop_frames=1000"), std::string::npos) << block;
    EXPECT_NE(block.find("resync_events=2"), std::string::npos) << block;
    // 漂移/PI/地板观测字段一次改净（5 字段）。
    EXPECT_NE(block.find("drift_ppm=2000.0"), std::string::npos) << block;
    EXPECT_NE(block.find("drift_valid=true"), std::string::npos) << block;
    EXPECT_NE(block.find("bl_ewma_ms=12.34"), std::string::npos) << block;
    EXPECT_NE(block.find("rate_integral=0.000123"), std::string::npos) << block;
    EXPECT_NE(block.find("drift_floor_ms=18.0"), std::string::npos) << block;
    EXPECT_EQ(block.find("mk="), std::string::npos) << "退役的 marker 计数不应再渲染: " << block;
    // 锁死归因 8 键（playout_state/play_floor_slot/arrival_ahead_slots/consecutive_oow/
    // max_target_slots/target_headroom_slots/forward_reanchors/last_drop_reason）。
    // forward_reanchors 区别于 forward_jumps（稳态前推）；play_floor_slot 区别于
    // target_floor_ms（几何地板）。
    s.playout.playout_state = 5; // DropToTarget
    s.playout.play_floor_slot = 147;
    s.playout.arrival_ahead_slots = -3;
    s.playout.consecutive_oow = 2;
    s.playout.max_target_slots = 45;
    s.playout.target_headroom_slots = 10;
    s.playout.forward_reanchors = 1;
    s.playout.last_drop_reason = 5; // ForwardReanchor
    const auto rendered = view.render_playout(s);
    EXPECT_NE(rendered.find("playout_state=drop_to_target"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("play_floor_slot=147"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("arrival_ahead_slots=-3"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("consecutive_oow=2"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("max_target_slots=45"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("target_headroom_slots=10"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("forward_reanchors=1"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("last_drop_reason=forward_reanchor"), std::string::npos) << rendered;
}

// target trace / audio-side application：po 末尾的 apply{} / hdrop{} 两组。
// apply{target_generation=...} 的代次与 TGT_EVAL/TGT_CHG 的 gen= 同一序列；
// rate_state= 是 RateLoopState 稳定短名；hdrop{} 是最近一次 DropToTarget 的动作现场。
TEST(SnapshotViewClientTest, PlayoutBlockRendersTargetTraceGroups)
{
    aqua::diagnostics::ClientDiagnosticsSnapshot s { };
    s.playout.target_slots = 6;
    s.playout.target_ms = 12.0;
    s.playout.lead_slots = 8;
    s.playout.lead_ms = 16.0;
    s.playout.bl_ewma_ms = 12.34;
    s.playout.rate_ratio = 1.005;
    s.playout.rate_integral = 0.000123;
    s.playout.target_generation = 7;
    s.playout.rate_state = 2; // RateLoopState::Reset
    s.playout.rate_saturated = true;
    s.playout.last_drop_reason = 1; // DropReason::HighWater
    s.playout.last_drop_target_slots = 6;
    s.playout.last_drop_target_gen = 5;
    s.playout.last_drop_lead_slots = 28;

    ClientSnapshotView view;
    const auto block = view.render_playout(s);
    EXPECT_NE(block.find("apply{target_generation=7 target_slots=6 target_ms=12.0 "
                         "lead_slots=8 lead_ms=16.0 bl_ewma_ms=12.34 rate_ratio=1.00500 "
                         "rate_integral=0.000123 rate_state=reset rate_saturated=true}"),
        std::string::npos)
        << block;
    EXPECT_NE(block.find("hdrop{reason=high_water target_slots=6 target_generation=5 lead_slots=28}"),
        std::string::npos)
        << block;
    // 默认值也必须渲染（不是空块）：target_generation=0 / rate_state=normal /
    // hdrop 全 0 + reason=none。
    aqua::diagnostics::ClientDiagnosticsSnapshot defaults { };
    const auto plain = view.render_playout(defaults);
    EXPECT_NE(plain.find("apply{target_generation=0 "), std::string::npos) << plain;
    EXPECT_NE(plain.find("rate_state=normal rate_saturated=false}"), std::string::npos) << plain;
    EXPECT_NE(plain.find("hdrop{reason=none target_slots=0 target_generation=0 lead_slots=0}"),
        std::string::npos)
        << plain;
}
