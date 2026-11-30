// ClientRuntime 级 push 门接线：未运行时 poll_control 仍安全。
//
// PushGate / ResyncQuiescence 的单元与真实 strand 集成见 runtime/gating/；
// 合成 resync e2e 回归见 client_runtime_resync_resilience_test.cpp
// （真实 ControlServer/UdpServer + ClientRuntimeTestAccess 注入缝）。

#include "aqua/runtime/client_runtime.h"

#include <asio.hpp>
#include <gtest/gtest.h>

namespace {

aqua::runtime::ClientRuntimeConfig make_valid_config()
{
    aqua::runtime::ClientRuntimeConfig cfg;
    cfg.server_ip = "127.0.0.1";
    cfg.server_port = 50052;
    cfg.client_name = "test-client";
    return cfg;
}

} // namespace

// ---- ClientRuntime：非 Running 态安全性（C-2b 范式）----

// Created 态（未连接、无 playout_controller_）：poll_control 的 resync 状态机
// 分支安全 no-op；stop 取消静止后仍安全（幂等 teardown 路径）。
TEST(ClientRuntimePushGateTest, PollControlSafeWhenNotRunning)
{
    asio::io_context io;
    aqua::runtime::ClientRuntime runtime(io, make_valid_config());

    EXPECT_EQ(runtime.poll_control(), aqua::runtime::ClientRuntime::ControlPoll::Continue);
    EXPECT_EQ(runtime.state(), aqua::runtime::RuntimeState::Created);
    runtime.stop();
    EXPECT_EQ(runtime.poll_control(), aqua::runtime::ClientRuntime::ControlPoll::Continue);
}
