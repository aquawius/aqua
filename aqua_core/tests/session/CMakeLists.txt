# tests/session/CMakeLists.txt
# session 模块测试：SessionManager（会话生命周期/心跳/族绑定）+ StreamProfile
#（codec × 包络几何准入）。
# 由 aqua_core/tests/CMakeLists.txt 通过 add_subdirectory(session) 引入。
#
# 原先寄住在 tests/net/session/ 下；include/aqua/session/ 是独立模块（且其实现在
# src/session/，属 aqua_core_base），故独立成树。
#
# 只链 aqua_core_base：两个用例都只碰 SessionManager / StreamProfile 本身，不拉起
# server 或 client runtime（源码里没有任何 *Server / *Client / *Runtime 符号引用），
# 也不需要 control/udp 那一侧的符号。std::jthread 用于并发建会话的用例。

find_package(Threads REQUIRED) # std::jthread（Linux 需 -pthread）

set(AQUA_SESSION_TEST_SOURCES
        session_manager_test.cpp
        stream_profile_test.cpp
)

add_executable(aqua_session_tests ${AQUA_SESSION_TEST_SOURCES})

target_link_libraries(aqua_session_tests PRIVATE
        aqua_core_base
        GTest::gtest_main
        Threads::Threads
)

include(GoogleTest)
gtest_discover_tests(aqua_session_tests)
