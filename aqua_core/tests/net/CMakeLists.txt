# tests/net/CMakeLists.txt
#
# net 模块测试：address_utils / UDP transport / control（协议、server、client）。
# 由 aqua_core/tests/CMakeLists.txt 通过 add_subdirectory(net) 引入。
#
# 测试同时使用服务端与客户端（udp 环回、control 环回），因此同时链接
# aqua_server_core 与 aqua_client_core；公共符号经两者传递的 aqua_core_base 提供。

find_package(Threads REQUIRED) # std::thread（Linux 需 -pthread）

set(AQUA_NET_TEST_SOURCES
        address/address_utils_test.cpp
        address/address_edge_cases_test.cpp
        address/ip_family_test.cpp
        udp/udp_loopback_test.cpp
        udp/udp_edge_cases_test.cpp
        udp/udp_protocol_test.cpp
        udp/udp_dual_stack_test.cpp
        udp/udp_client_liveness_test.cpp
        udp/udp_fragmented_receive_test.cpp
        udp/udp_arrival_executor_rehearsal_test.cpp
        udp/udp_arrival_measure_test.cpp
        udp/network_frame_test.cpp
        udp/network_frame_boundary_test.cpp
        udp/frame_assembler_test.cpp
        udp/stream_table_test.cpp
        packet_store_test.cpp
        packet_store_concurrency_test.cpp
        packet_store_audit_test.cpp
        control/control_protocol_test.cpp
        control/control_server_test.cpp
        control/control_client_test.cpp
        session/session_manager_test.cpp
        session/stream_profile_test.cpp
        runtime/audio_network_dispatcher_test.cpp
        runtime/packet_geometry_test.cpp
        runtime/runtime_state_test.cpp
        runtime/server_runtime_config_test.cpp
        runtime/server_runtime_diagnostics_test.cpp
        runtime/client_runtime_config_test.cpp
        runtime/client_runtime_diagnostics_test.cpp
        runtime/client_runtime_control_wake_test.cpp
        runtime/client_runtime_push_gate_test.cpp
        runtime/client_runtime_resync_resilience_test.cpp
        runtime/client_runtime_ah_diag_test.cpp
        runtime/timeline_jump_test.cpp
)

add_executable(aqua_net_tests ${AQUA_NET_TEST_SOURCES})

target_link_libraries(aqua_net_tests PRIVATE
        aqua_server_core
        aqua_client_core
        GTest::gtest_main
        Threads::Threads
)

# 测试共享 helper（io_thread.h）放本目录，加入 include 路径供各测试直接 #include。
target_include_directories(aqua_net_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

include(GoogleTest)
gtest_discover_tests(aqua_net_tests)
