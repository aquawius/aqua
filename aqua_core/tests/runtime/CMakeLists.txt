# tests/runtime/CMakeLists.txt
# runtime 模块测试：server_runtime / client_runtime / audio_network_dispatcher /
# packet_geometry / runtime_state / timeline_jump。
# 由 aqua_core/tests/CMakeLists.txt 通过 add_subdirectory(runtime) 引入。
#
# 原先这批测试寄住在 tests/net/runtime/ 下，和 address/udp/control 一起编进
# aqua_net_tests；include/aqua/runtime/ 早已是独立模块（不在 net 下），故独立成树。
#
# 必须同时链接两个 core：src/runtime/ 本身就分属两侧
# （server_runtime.cpp / audio_network_dispatcher.cpp 在 aqua_server_core，
# 客户端侧 client_runtime.cpp 在 aqua_client_core）；此外 server/client runtime
# 用例是真在 loopback 上拉起对端（udp_server / control_server 收包）来驱动客户端
# 状态机的（client_runtime_ah_diag / _resync_resilience / _push_gate / _fixed_target），
# 单链一侧会缺符号。

find_package(Threads REQUIRED) # std::jthread / std::thread（Linux 需 -pthread）

set(AQUA_RUNTIME_TEST_SOURCES
        server_runtime_config_test.cpp
        server_runtime_diagnostics_test.cpp
        server_runtime_udp_health_test.cpp
        audio_network_dispatcher_test.cpp
        timeline_jump_test.cpp
        client_runtime_config_test.cpp
        client_runtime_diagnostics_test.cpp
        client_runtime_control_wake_test.cpp
        gating/device_event_window_test.cpp
        gating/push_gate_test.cpp
        gating/resync_quiescence_test.cpp
        gating/push_gate_strand_test.cpp
        client_runtime_push_gate_test.cpp
        client_runtime_resync_resilience_test.cpp
        client_runtime_ah_diag_test.cpp
        client_runtime_fixed_target_test.cpp
        runtime_public_api_test.cpp
        packet_geometry_test.cpp
        runtime_state_test.cpp
        rt_allocation_guard_test.cpp
        ../support/allocation_guard.cpp
)

add_executable(aqua_runtime_tests ${AQUA_RUNTIME_TEST_SOURCES})

target_link_libraries(aqua_runtime_tests PRIVATE
        aqua_server_core
        aqua_client_core
        GTest::gtest_main
        Threads::Threads
)

# 共享 helper（tests/support/io_thread.h）：3 个 runtime 用例直接 #include 它，
# 与 net 树共用同一份，因此把 tests/ 加入 include 路径。
target_include_directories(aqua_runtime_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)

include(GoogleTest)
aqua_discover_tests(aqua_runtime_tests)
