# UDP 损伤代理（自适应低延迟试验台工具，规格见 doc/testing.md §6）。
# host-only：Android preset 已 AQUA_BUILD_APPS=OFF，父目录再按平台守卫一次。
# 依赖仅 asio / spdlog，不链接 aqua_core_*（工具独立，不进音频路径）。

find_package(asio CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)

add_library(aqua_udp_impair_lib STATIC
        impair_engine.cpp
        relay.cpp
        control.cpp
)
target_include_directories(aqua_udp_impair_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aqua_udp_impair_lib PUBLIC
        asio::asio
        spdlog::spdlog
)
if (WIN32)
    target_compile_definitions(aqua_udp_impair_lib PUBLIC
            _WIN32_WINNT=0x0A00 WIN32_LEAN_AND_MEAN NOMINMAX
    )
    target_link_libraries(aqua_udp_impair_lib PUBLIC ws2_32)
endif ()

add_executable(aqua_udp_impair main.cpp)
target_link_libraries(aqua_udp_impair PRIVATE aqua_udp_impair_lib)
if (WIN32)
    target_link_libraries(aqua_udp_impair PRIVATE winmm) # timeBeginPeriod：steady_timer 1ms 分辨率
endif ()

if (AQUA_BUILD_TEST)
    find_package(Threads REQUIRED)
    add_executable(aqua_udp_impair_test
            tests/impair_engine_test.cpp
            tests/control_protocol_test.cpp
            tests/relay_integration_test.cpp
    )
    target_link_libraries(aqua_udp_impair_test PRIVATE
            aqua_udp_impair_lib
            GTest::gtest_main
            Threads::Threads
    )
    target_compile_definitions(aqua_udp_impair_test PRIVATE
            AQUA_UDP_IMPAIR_EXE="$<TARGET_FILE:aqua_udp_impair>"
    )
    add_dependencies(aqua_udp_impair_test aqua_udp_impair)
    include(GoogleTest)
    gtest_discover_tests(aqua_udp_impair_test)
endif ()