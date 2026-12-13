# aqua_app 侧测试：CLI 前端与 Core 的契约。
#
# 为什么放在 aqua_app 而不是 aqua_core：被测对象是 CLI 前端
# （cli/cli_parser/cli_parser_client.cpp），它只被两个 CLI 可执行目标编译，不是库。
# 这里是它的第一个测试宿主。
#
# 依赖：CLI parser 实现直接编进本目标（与 aqua_client_cli 重复编译一次，
# 换取"不改动任何现有目标"的零风险）；cxxopts 由父目录的 find_package 提供。
# 只在 AQUA_BUILD_TEST 时由 aqua_app/CMakeLists.txt 引入。

find_package(Threads REQUIRED)

# ---- CLI SignalGuard 子进程回归 ----
# 测试通过就绪管道等待 probe 完成安装，再发真实进程信号；首信号输出证明
# handler 已完成重挂，第二信号不会被启动/退出竞态吞掉。
add_executable(aqua_signal_guard_probe
        ../cli/signal_guard_probe.cpp
)
target_link_libraries(aqua_signal_guard_probe PRIVATE
        aqua_cli_signal_guard
        aqua_core_foundation
)

add_executable(aqua_cli_signal_tests
        cli_signal_guard_test.cpp
)
target_link_libraries(aqua_cli_signal_tests PRIVATE
        aqua_cli_signal_guard
        GTest::gtest_main
)
target_compile_definitions(aqua_cli_signal_tests PRIVATE
        AQUA_SIGNAL_GUARD_PROBE="$<TARGET_FILE:aqua_signal_guard_probe>"
)
if (MSVC)
    target_compile_definitions(aqua_cli_signal_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
endif ()

aqua_discover_tests(aqua_cli_signal_tests)

add_executable(aqua_cli_contract_tests
        cli_endpoint_contract_test.cpp
        cli_client_options_contract_test.cpp
        cli_server_contract_test.cpp
)

target_link_libraries(aqua_cli_contract_tests PRIVATE
        aqua_cli_parser_client
        aqua_cli_parser_server
        GTest::gtest_main
        Threads::Threads
)

include(GoogleTest)
aqua_discover_tests(aqua_cli_contract_tests)

add_test(NAME aqua_playout_preset_contract
        COMMAND ${CMAKE_COMMAND}
        -DROOT=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/verify_playout_contract.cmake)

add_test(NAME aqua_internal_version_contract
        COMMAND ${CMAKE_COMMAND}
        -DROOT=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_CURRENT_SOURCE_DIR}/verify_version_contract.cmake)

# ---- UI 字符串契约（i18n 预处理防回归）----
# 去注释后 CJK 字面量只允许存在于目录本体与棘轮白名单（只准减少不准增加），
# 其余 gui 源必须走 UiStringId 目录；白名单与基线见脚本头部注释。
find_package(Python3 COMPONENTS Interpreter REQUIRED)
add_test(NAME aqua_ui_strings_contract
        COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_CURRENT_SOURCE_DIR}/verify_ui_strings_contract.py
        ${CMAKE_SOURCE_DIR})

if (AQUA_BUILD_GUI)
    add_executable(aqua_gui_appearance_tests
            ui_appearance_test.cpp
    )
    target_link_libraries(aqua_gui_appearance_tests PRIVATE
            aqua_gui_common
            GTest::gtest_main
            Threads::Threads
    )
    if (MSVC)
        target_compile_definitions(aqua_gui_appearance_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()
    aqua_discover_tests(aqua_gui_appearance_tests)

    add_executable(aqua_gui_log_encoding_tests
            gui_log_encoding_test.cpp
    )
    target_link_libraries(aqua_gui_log_encoding_tests PRIVATE
            aqua_gui_common
            GTest::gtest_main
            Threads::Threads
    )
    # UTF-8/UTF-16 转换已进 include/aqua/util/utf8_utf16.h，不再需要 core 的 src/。
    # ACP 测试文本与 aqua_core 的 logger 测试共用 tests/support/acp_test_text.h。
    target_include_directories(aqua_gui_log_encoding_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../../aqua_core/tests
    )

    if (MSVC)
        target_compile_definitions(aqua_gui_log_encoding_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()
    aqua_discover_tests(aqua_gui_log_encoding_tests)

    add_executable(aqua_gui_server_encoding_tests
            gui_server_encoding_test.cpp
    )
    target_link_libraries(aqua_gui_server_encoding_tests PRIVATE
            aqua_core_base
            aqua_gui_common
            imgui::imgui
            SDL3::SDL3
            GTest::gtest_main
            Threads::Threads
    )
    target_include_directories(aqua_gui_server_encoding_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../gui/common
            ${CMAKE_CURRENT_SOURCE_DIR}/../gui/server
    )
    if (MSVC)
        target_compile_definitions(aqua_gui_server_encoding_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()
    aqua_discover_tests(aqua_gui_server_encoding_tests)

    add_executable(aqua_gui_client_settings_tests
            gui_client_settings_test.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/../gui/client/app_settings.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/../gui/client/playout_presets.cpp
    )
    target_link_libraries(aqua_gui_client_settings_tests PRIVATE
            aqua_gui_common
            GTest::gtest_main
            Threads::Threads
    )
    target_include_directories(aqua_gui_client_settings_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../gui/client
    )
    if (MSVC)
        target_compile_definitions(aqua_gui_client_settings_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()
    aqua_discover_tests(aqua_gui_client_settings_tests)

    # 会话自动重连策略是纯函数（不依赖 asio/SDL/ImGui），host 上直接单测：
    # client_session.cpp 整文件没有测试宿主，而"退避序列 / 重连耗尽 / 健康会话
    # 才清零"这三条规则各对应过一次真实事故，先把可纯化的部分钉住。
    add_executable(aqua_gui_session_policy_tests
            session_retry_policy_test.cpp
    )
    target_link_libraries(aqua_gui_session_policy_tests PRIVATE
            GTest::gtest_main
    )
    target_include_directories(aqua_gui_session_policy_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../gui/client
    )
    if (MSVC)
        target_compile_definitions(aqua_gui_session_policy_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()
    aqua_discover_tests(aqua_gui_session_policy_tests)

    add_executable(aqua_gui_settings_tests
            gui_settings_io_test.cpp
            ${CMAKE_CURRENT_SOURCE_DIR}/../gui/server/server_settings.cpp
    )
    target_link_libraries(aqua_gui_settings_tests PRIVATE
            aqua_gui_common
            GTest::gtest_main
    )
    target_include_directories(aqua_gui_settings_tests PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../gui/server
    )
    if (MSVC)
        target_compile_definitions(aqua_gui_settings_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()
    aqua_discover_tests(aqua_gui_settings_tests)

    add_executable(aqua_gui_sdl_log_bridge_tests
            sdl_log_bridge_test.cpp
    )
    target_link_libraries(aqua_gui_sdl_log_bridge_tests PRIVATE
            aqua_gui_common
            GTest::gtest_main
            Threads::Threads
    )
    if (MSVC)
        target_compile_definitions(aqua_gui_sdl_log_bridge_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()
    aqua_discover_tests(aqua_gui_sdl_log_bridge_tests)

    add_executable(aqua_gui_log_panel_tests
            ui_log_panel_test.cpp
    )
    target_link_libraries(aqua_gui_log_panel_tests PRIVATE
            aqua_gui_common
            GTest::gtest_main
            Threads::Threads
    )
    if (MSVC)
        target_compile_definitions(aqua_gui_log_panel_tests PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif ()
    aqua_discover_tests(aqua_gui_log_panel_tests)

    get_property(aqua_gui_tests DIRECTORY PROPERTY TESTS)
    foreach (test_name IN LISTS aqua_gui_tests)
        if (test_name MATCHES "^(Client|Server)SettingsPersistenceTest\\.")
            set_tests_properties(${test_name} PROPERTIES
                    RESOURCE_LOCK aqua_gui_settings_persistence)
        endif ()
    endforeach ()
endif ()
