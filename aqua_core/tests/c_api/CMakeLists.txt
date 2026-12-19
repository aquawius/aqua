# c_api 模块测试：C API host 冒烟（生命周期 / 枚举镜像 / null handle 防护）。
# 不依赖真 server / 真音频设备；仅 host 平台构建（Android preset AQUA_BUILD_TEST=OFF）。
if (NOT AQUA_BUILD_C_API)
    message(WARNING "tests/c_api: AQUA_BUILD_C_API is OFF; c_api tests skipped")
    return()
endif ()

add_executable(aqua_capi_test
        aqua_capi_test.cpp
)
target_link_libraries(aqua_capi_test PRIVATE
        aqua_capi
        # 契约测试直接调用 Core 的 validate_client_playout_config（数值/区间归 Core），
        # 不复制一套校验规则。aqua_capi 已私有链接同一静态库，不新增运行期对象。
        aqua_client_core
        GTest::gtest_main
)
target_include_directories(aqua_capi_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_BINARY_DIR}/include
        # 私有测试缝：C API 配置装配（纯函数）与生产路径同源；src 不进安装头。
        # UTF-8/UTF-16 转换已迁到 include/aqua/util/utf8_utf16.h，不再需要这里的它。
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/c_api
)
set_target_properties(aqua_capi_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
)
if (WIN32)
    set_target_properties(aqua_capi_test PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/bin
            RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/bin
    )
endif ()

# 测试 exe 与 aqua_capi 同输出目录（<build>/bin），依赖 DLL 由 vcpkg
# applocal 就地拷贝，无需额外拷贝步骤。

include(GoogleTest)
aqua_discover_tests(aqua_capi_test)

add_executable(aqua_capi_header_c_test aqua_capi_header_c_test.c)
target_link_libraries(aqua_capi_header_c_test PRIVATE aqua_capi)
set_target_properties(aqua_capi_header_c_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
        C_STANDARD 11
        C_STANDARD_REQUIRED ON
)
if (WIN32)
    set_target_properties(aqua_capi_header_c_test PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/bin
            RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/bin
    )
endif ()
add_test(NAME aqua_capi_header_c COMMAND aqua_capi_header_c_test)
