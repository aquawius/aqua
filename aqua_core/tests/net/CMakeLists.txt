# tests/net/CMakeLists.txt
#
# net 模块测试：address_utils / UDP transport / control（协议、server、client）。
# 由 aqua_core/tests/CMakeLists.txt 通过 add_subdirectory(net) 引入。
#
# 目录与 include/aqua/net/ 一一对应（address / control / udp）；runtime / session /
# packet_store 的测试已随各自的模块归属迁出到 tests/runtime/、tests/session/、
# tests/audio/playout/，不再借住在 net 下。
#
# 测试同时使用服务端与客户端（udp 环回、control 环回），因此同时链接
# aqua_server_core 与 aqua_client_core；公共符号经两者传递的 aqua_core_base 提供。

find_package(Threads REQUIRED) # std::thread（Linux 需 -pthread）

set(AQUA_NET_TEST_SOURCES
        address/address_utils_test.cpp
        address/address_edge_cases_test.cpp
        address/ip_family_test.cpp
        address/local_addresses_test.cpp
        udp/udp_loopback_test.cpp
        udp/udp_reply_source_test.cpp
        udp/udp_edge_cases_test.cpp
        udp/udp_protocol_test.cpp
        udp/udp_dual_stack_test.cpp
        udp/udp_client_liveness_test.cpp
        udp/udp_fragmented_receive_test.cpp
        udp/network_frame_test.cpp
        udp/network_frame_boundary_test.cpp
        udp/rtp_counter_test.cpp
        udp/frame_assembler_test.cpp
        control/stream_table_test.cpp
        control/control_protocol_test.cpp
        control/control_server_test.cpp
        control/control_client_test.cpp
)

add_executable(aqua_net_tests ${AQUA_NET_TEST_SOURCES})

target_link_libraries(aqua_net_tests PRIVATE
        aqua_server_core
        aqua_client_core
        GTest::gtest_main
        Threads::Threads
)

# 测试共享 helper 放 tests/support/（io_thread.h 被 net 与 runtime 两棵测试树同时使用），
# 因此这里把 tests/ 本身加进 include 路径，各测试统一写 #include "support/io_thread.h"。
target_include_directories(aqua_net_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)

include(GoogleTest)
aqua_discover_tests(aqua_net_tests)
