cmake_minimum_required(VERSION 4.2)

###################################### VERSIONS ########################################
# 单一版本源 AQUA_VERSION，与根目录 vcpkg.json 的 version 字段保持一致
# （vcpkg.json 是纯字面量、无法引用 CMake 变量，改动时二者需手动同步）。
# 其余版本号（core 版本头 / CLI 版本头 / Android build.gradle.kts）由此派生。
set(AQUA_VERSION "0.5.0")
set(AQUA_CORE_VERSION "${AQUA_VERSION}")
set(AQUA_SERVER_CLI_VERSION "${AQUA_VERSION}")
set(AQUA_CLIENT_CLI_VERSION "${AQUA_VERSION}")
# Android App 侧（aqua_app/aqua_android/app/build.gradle.kts）自己按上面的 AQUA_VERSION 字面量
# 正则解析并计算 versionName/versionCode，故此处不再派生 Android 专用变量（曾有一对
# AQUA_ANDROID_VERSION / AQUA_ANDROID_VERSION_CODE，无任何消费者，已删）。

# CLI --version 附带的 git 短哈希：configure 时探测（非 build 时），
# 即 CMake 重新 configure 时才刷新；找不到 git / 非 git 检出时回退 "unknown"。
# -dirty 只看已跟踪文件的改动（--untracked-files=no），忽略 temp/、.workbuddy/ 等未跟踪目录。
find_package(Git QUIET)
set(AQUA_GIT_HASH "unknown")
if (GIT_FOUND AND EXISTS "${CMAKE_SOURCE_DIR}/.git")
    execute_process(COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
            OUTPUT_VARIABLE AQUA_GIT_HASH
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
    if (AQUA_GIT_HASH STREQUAL "")
        set(AQUA_GIT_HASH "unknown")
    else ()
        execute_process(COMMAND ${GIT_EXECUTABLE} status --porcelain --untracked-files=no
                WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
                OUTPUT_VARIABLE aqua_git_status_output
                OUTPUT_STRIP_TRAILING_WHITESPACE
                ERROR_QUIET)
        if (NOT aqua_git_status_output STREQUAL "")
            string(APPEND AQUA_GIT_HASH "-dirty")
        endif ()
    endif ()
endif ()

###################################### PROJECT ########################################
project(aqua VERSION "${AQUA_VERSION}" LANGUAGES C CXX)


set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (MSVC)
    add_compile_options(/utf-8 /W4)
else ()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif ()

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # GCC 可能把非 lock-free 的 std::atomic<SwitchResult> 降级为
    # __atomic_load/__atomic_store（libatomic），必须显式链接以覆盖所有测试/前端。
    link_libraries(atomic)
endif ()

# ---- 工具链前置：std::jthread / std::stop_token ----
# 全仓库的并发原语（jthread 线程 + stop_token 协作取消），无回退实现，缺失时
# 编译期是几百行 "no type named 'jthread'" 迷雾。这里在 configure 期钉死结论：
# MSVC 19.28+ / libstdc++ 10+ 原生提供；libc++ 自 LLVM 20（Android NDK r29+）
# 转正，LLVM 18（NDK r27）里仅 -fexperimental-library 可见，不符合本项目工具链
# 基线（CI 与开发机均钉 NDK 30.0.16248370）。
include(CheckCXXSourceCompiles)
check_cxx_source_compiles([=[
#include <stop_token>
#include <thread>
int main()
{
    std::jthread worker([](std::stop_token) { });
    worker.request_stop();
    return 0;
}
]=] AQUA_HAVE_STD_JTHREAD)
if (NOT AQUA_HAVE_STD_JTHREAD)
    message(FATAL_ERROR
        "std::jthread/std::stop_token 在当前工具链不可用。本项目要求其原生提供："
        "MSVC 19.28+ / libstdc++ 10+ / libc++ 需 LLVM 20+（Android NDK r29+）。"
        "更旧的 libc++（如 NDK r27 / LLVM 18）只在 -fexperimental-library 下暴露"
        "这些类型，与本项目工具链基线不符。")
endif ()

###################################### 编译开关 ########################################
# 核心库：分别编译服务端 / 客户端核心（均依赖公共 aqua_core_base）
option(AQUA_BUILD_SERVER_CORE "Build the aqua server core library" ON)
option(AQUA_BUILD_CLIENT_CORE "Build the aqua client core library" ON)

# 测试与调试
option(AQUA_BUILD_TEST "Build tests" ON)
option(AQUA_SERVER_RT_DEBUG_LOG "Enable synchronous realtime-thread diagnostic logging on the server audio path (capture callback, packetizer, paced dispatcher, broadcast; development only, breaks RT contract)" OFF)
option(AQUA_CLIENT_RT_DEBUG_LOG "Enable synchronous realtime-thread diagnostic logging on the client audio path (JitterBuffer pull/decide, playback callback; development only, breaks RT contract)" OFF)
option(AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG "Enable control-plane diagnostic logging for the client playout target loop (JitterEstimator / TargetController / ClientRuntime decisions; development only)" OFF)

# 应用层（CLI 等原生前端，位于 aqua_app/）；Android 等移动端为独立工程（gradle），不参与本 CMake
option(AQUA_BUILD_APPS "Build application targets under aqua_app/" ON)

# 桌面 GUI 客户端（aqua_client_gui，Dear ImGui + SDL3）。其依赖（imgui / sdl3）声明在
# vcpkg manifest feature "gui" 里，由桌面 preset 的 VCPKG_MANIFEST_FEATURES（"tests;gui;server"）
# 激活。关闭本选项时不定义 target、不 find_package；若同时把 preset 的 feature 关掉
# （-DVCPKG_MANIFEST_FEATURES="tests;server"），vcpkg 也不会下载/编译这两个依赖。
option(AQUA_BUILD_GUI "Build the desktop GUI client (aqua_client_gui: Dear ImGui + SDL3)" ON)

# client 侧 C API 共享库（aqua_core 的 aqua_capi 目标，产物 libaqua.so / aqua.dll）。
# Android preset 交叉编译开启产出 libaqua.so 供 app jniLibs 打包；
# Windows host 亦可开启以构建 DLL 并运行冒烟测试。
option(AQUA_BUILD_C_API "Build the client C API shared library (aqua_capi)" OFF)

# 在进入子目录前校验目标组合，避免缺失 core 时到生成或链接阶段才失败。
if (AQUA_BUILD_C_API AND NOT AQUA_BUILD_CLIENT_CORE)
    message(FATAL_ERROR
            "AQUA_BUILD_C_API=ON 需要 AQUA_BUILD_CLIENT_CORE=ON："
            "aqua_capi 链接 aqua_client_core。请开启 client core，或关闭 C API。")
endif ()

if (AQUA_BUILD_APPS AND NOT (AQUA_BUILD_SERVER_CORE AND AQUA_BUILD_CLIENT_CORE))
    message(FATAL_ERROR
            "AQUA_BUILD_APPS=ON 需要同时开启 AQUA_BUILD_SERVER_CORE 与 "
            "AQUA_BUILD_CLIENT_CORE：aqua_app 无条件创建两个 CLI 目标，"
            "开启测试时测试也链接两端 core。请开启两端 core，或关闭 AQUA_BUILD_APPS。")
endif ()

###################################### 测试基础设施 ########################################
# GTest 与 CTest 由顶层统一准备，各 tests 子目录直接使用 GTest:: 目标。
if (AQUA_BUILD_TEST)
    find_package(GTest CONFIG REQUIRED)
    enable_testing()
    function(aqua_discover_tests target)
        gtest_discover_tests(${target} PROPERTIES TIMEOUT 180)
    endfunction()
endif ()

###################################### CORE ########################################
# 核心库构建逻辑（依赖查找 / proto 生成 / 版本头 / 三核心目标 / 测试）自包含于
# aqua_core/CMakeLists.txt。
add_subdirectory(aqua_core)

###################################### APPS ########################################
# 应用层（CLI 等原生前端）：构建逻辑自包含于 aqua_app/CMakeLists.txt
#（cli_version 生成、CLI 可执行目标等）。
if (AQUA_BUILD_APPS AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/aqua_app/CMakeLists.txt")
    add_subdirectory(aqua_app)
endif ()
