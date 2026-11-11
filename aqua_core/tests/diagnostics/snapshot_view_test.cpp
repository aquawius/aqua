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
    ExpectBlock(view.render_queue(s), "depth=");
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
    ExpectBlock(view.render_jb(s), "anchored=");
    ExpectBlock(view.render_jc(s), "adaptive=");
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
// psv 的计数**渲染格式**是 T/D/R（总计 / 增量 / 每秒速率）。
//
// 注意这条测试的边界：它手工构造快照再渲染，绕过了 take_diagnostics_snapshot()，
// 所以它证明的是"渲染格式"，**不是**"采集侧不归零"。后者由真实 60 s 运行的
// 末行 total 证明（见 playout_store 段的结构体注释与运行记录）。
// 改前（裸 field）这条会失败：渲染出来是 `miss=5`，没有两个 `/`。
TEST(SnapshotViewClientTest, PlayoutStoreCountersRenderAsTotals)
{
    aqua::diagnostics::ClientDiagnosticsSnapshot s { };
    s.playout_store.enabled = true;
    s.playout_store.missing_slots = 5;
    s.playout_store.silence_frames = 875;

    ClientSnapshotView view;
    const auto first = view.render_psv(s);
    ASSERT_FALSE(first.empty());
    // T/D/R：总计 / 增量 / 每秒速率 → 至少两个 '/'
    const auto slashes = std::count(first.begin(), first.end(), '/');
    EXPECT_GE(slashes, 2) << "psv 计数器必须是 T/D/R：" << first;
    EXPECT_NE(first.find("miss=5/"), std::string::npos) << first;

    // 第二次：累计值增长，总计必须 ≥ 第一次（不是归零后重新开始）
    s.playout_store.missing_slots = 7;
    const auto second = view.render_psv(s);
    EXPECT_NE(second.find("miss=7/"), std::string::npos) << second;

    // 未启用 store 时整块为空
    aqua::diagnostics::ClientDiagnosticsSnapshot off { };
    off.playout_store.enabled = false;
    EXPECT_TRUE(view.render_psv(off).empty());
}
