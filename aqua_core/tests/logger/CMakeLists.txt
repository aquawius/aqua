# tests/logger/CMakeLists.txt
# logger 模块测试。由 tests/CMakeLists.txt 引入。

add_executable(aqua_tests
        logger_test.cpp
)

# support/acp_test_text.h 等测试共享 helper（tests/support/）。
target_include_directories(aqua_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/..)

target_link_libraries(aqua_tests PRIVATE
        aqua_core_base  # logger 实现 + PUBLIC include（include/aqua），无需额外链接
        GTest::gtest_main
)

include(GoogleTest)
aqua_discover_tests(aqua_tests)
