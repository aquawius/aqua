// snapshot_view 冒烟测试：用真实的快照（值初始化）驱动 ServerSnapshotView /
// ClientSnapshotView 的每一个模块渲染方法，确认它们都产出紧凑的 "k=v k=v ..." 内容，
// 且每个块以预期的领先键开头。这等价于 server_main / client_main 里注册给
// SnapshotLine 的 lambda 所产出的内容（外层 module{...} 由 SnapshotLine 加）。
//
// 读法见 aqua_core/doc/diagnostics.md。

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
    ExpectBlock(view.render_audio(s), "capture=");
    ExpectBlock(view.render_capture(s), "ev=");
    ExpectBlock(view.render_packetizer(s), "blk=");
    ExpectBlock(view.render_ring(s), "backlog_ms=");
    ExpectBlock(view.render_dispatcher(s), "enc=");
    // net 块以逐族 "served=" 开头（先说明本实例在服务哪几族），合计速率仍在同一行。
    const auto net_block = view.render_net(s);
    ExpectBlock(net_block, "served=");
    EXPECT_NE(net_block.find("rx="), std::string::npos);
    ExpectBlock(view.render_sessions(s), "act=");
}

TEST(SnapshotViewClientTest, AllModuleBlocksRenderCompact)
{
    ClientDiagnosticsSnapshot s { };
    ClientSnapshotView view;

    ExpectBlock(view.render_state(s), "state=");
    ExpectBlock(view.render_net(s), "rx=");
    // anchored 现在排在最前（读任何"年龄"类指标前必须先看它）。
    ExpectBlock(view.render_playout(s), "on=");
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
    EXPECT_EQ(block.find("v4rx="), std::string::npos);

    // 双族：展开逐族 rx/tx —— "哪一族零收包"必须能一眼看见。
    s.net.transport.served_v6 = true;
    s.net.transport.v6.rx_packets = 7;
    block = view.render_net(s);
    EXPECT_NE(block.find("served=v4+v6 "), std::string::npos);
    EXPECT_NE(block.find("v4rx="), std::string::npos);
    EXPECT_NE(block.find("v6rx="), std::string::npos);
}

TEST(SnapshotViewServerTest, StateBlockIncludesUdpPort)
{
    ServerDiagnosticsSnapshot s { };
    ServerSnapshotView view(AudioCaptureSource::OUTPUT_LOOPBACK);
    const std::string rendered = view.render_state(s, 9000);
    // udp 端口应出现在 state 块内。
    EXPECT_NE(rendered.find("udp=9000"), std::string::npos);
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
    EXPECT_NE(first.find("miss=5/"), std::string::npos) << first;

    // 第二次：累计值增长，总计必须 ≥ 第一次（不是归零后重新开始）。
    s.playout.missing_slots = 7;
    const auto second = view.render_playout(s);
    EXPECT_NE(second.find("miss=7/"), std::string::npos) << second;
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
    EXPECT_NE(block.find("on=true"), std::string::npos) << block;
    EXPECT_NE(block.find("anchored=true"), std::string::npos) << block;
    EXPECT_NE(block.find("cap=55"), std::string::npos) << block;
    EXPECT_NE(block.find("lead=10(18.2ms)"), std::string::npos) << block;
    EXPECT_NE(block.find("tgt=11(22.0ms)"), std::string::npos) << block;
    EXPECT_NE(block.find("epoch=3"), std::string::npos) << block;
    EXPECT_NE(block.find("reanc=2/"), std::string::npos) << block;
    EXPECT_NE(block.find("restart_reanc=1"), std::string::npos) << block;
    EXPECT_NE(block.find("ratio=1.01000"), std::string::npos) << block;
    EXPECT_NE(block.find("dec_p99_us=70.0"), std::string::npos) << block;
    EXPECT_NE(block.find("late=4/"), std::string::npos) << block;
    EXPECT_NE(block.find("oow=2/"), std::string::npos) << block;
    EXPECT_NE(block.find("plc=3/"), std::string::npos) << block;
    EXPECT_NE(block.find("fill=5/"), std::string::npos) << block;
    // 状态机恢复计数（与 reanc 同口径渲染）。
    EXPECT_NE(block.find("drop=4"), std::string::npos) << block;
    EXPECT_NE(block.find("drop_fr=1000"), std::string::npos) << block;
    EXPECT_NE(block.find("resync=2"), std::string::npos) << block;
    // 漂移/PI/地板观测字段一次改净（5 字段）。
    EXPECT_NE(block.find("drift=2000.0"), std::string::npos) << block;
    EXPECT_NE(block.find("drift_ok=true"), std::string::npos) << block;
    EXPECT_NE(block.find("bl_ewma=12.34"), std::string::npos) << block;
    EXPECT_NE(block.find("I=0.000123"), std::string::npos) << block;
    EXPECT_NE(block.find("dfloor=18.0"), std::string::npos) << block;
    EXPECT_EQ(block.find("mk="), std::string::npos) << "退役的 marker 计数不应再渲染: " << block;
    // 锁死归因 8 键（state/pfloor/ah/oow_now/tmax/hr/freanc/drop_r）。
    // freanc 区别于 fwd（稳态前推）；pfloor 区别于 floor（几何地板）。
    s.playout.playout_state = 5; // DropToTarget
    s.playout.play_floor_slot = 147;
    s.playout.arrival_ahead_slots = -3;
    s.playout.consecutive_oow = 2;
    s.playout.max_target_slots = 45;
    s.playout.target_headroom_slots = 10;
    s.playout.forward_reanchors = 1;
    s.playout.last_drop_reason = 5; // ForwardReanchor
    const auto rendered = view.render_playout(s);
    EXPECT_NE(rendered.find("state=drop_to_target"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("pfloor=147"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("ah=-3"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("oow_now=2"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("tmax=45"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("hr=10"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("freanc=1"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("drop_r=forward_reanchor"), std::string::npos) << rendered;
}
