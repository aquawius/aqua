# aqua_core 构建脚本（自包含的核心库）。
#
# 产出窄静态库：foundation / media / capture_format / session / net / devices / diagnostics。
# aqua_core_base 保留为 INTERFACE 兼容门面；server/client 只编入各自音频路径。
# aqua_core_contracts 统一传播公共头与生成版本头。
#
# 采集与回放分属两个程序：server 只编译采集，client 只编译回放。
# 不要在同一个 core 里同时编入 capture 与 playback。
#
# 目录约定：
#   include/aqua/  公共头（按模块）；src/  实现（按模块；平台后端将来进 src/<模块>/backend/）
#   tests/         测试
# 版本头由 include/aqua/version.h.in 生成到 ${CMAKE_BINARY_DIR}/include/aqua/version.h，
# 经 aqua_core_contracts 对外可见（#include <aqua/version.h>）。

# 项目自带的 Find 模块放在 aqua_core/cmake/：它们只服务 core 的依赖解析，
# 不应该出现在顶层目录里（speexdsp 的 vcpkg 端口不导出 CMake config，见该文件开头）。
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

find_package(asio CONFIG REQUIRED)
find_package(Opus CONFIG REQUIRED)
find_package(spdlog CONFIG REQUIRED)
# speexdsp 没有 CMake config 包（只有头文件 + 库 + pkgconfig），走项目自带的 Find 模块。
# 只服务端采集的 Opus 48k 采样率转换需要它；client-only / Android 预设不安装、不链接。
if (AQUA_BUILD_SERVER_CORE OR AQUA_BUILD_TEST)
    find_package(SpeexDSP REQUIRED)
endif ()

# ---- 控制面：自有 TCP 协议（net/control/），不再依赖 gRPC / protobuf ----

# ---- 版本头（模板放公共头目录，生成物镜像到构建目录）----
configure_file(include/aqua/version.h.in
        ${CMAKE_BINARY_DIR}/include/aqua/version.h
        @ONLY
)

# ---- 公共契约：只传播头文件与生成版本头，不拥有实现 ----
add_library(aqua_core_contracts INTERFACE)
target_include_directories(aqua_core_contracts INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_BINARY_DIR}/include
)

# ---- 模块公共头目标：显式声明依赖 DAG ----
# 物理 include 根仍保持 include/，以兼容既有 <aqua/...> 源码路径；模块边界由
# 头目标图 + aqua_include_boundary_contract 共同约束，避免“所有目标可见所有头”。
set(AQUA_PUBLIC_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/include/aqua)

file(GLOB AQUA_AUDIO_BASE_HEADERS CONFIGURE_DEPENDS
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/audio_*.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/duration.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/playback/playback_state.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/capture/capture_state.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/config/*.h)
file(GLOB AQUA_FOUNDATION_HEADERS CONFIGURE_DEPENDS
        ${AQUA_PUBLIC_INCLUDE_DIR}/logger/*.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/net/address/*.h)
file(GLOB AQUA_MEDIA_HEADERS CONFIGURE_DEPENDS
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/codec/*.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/buffer/*.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/format/*.h)
file(GLOB AQUA_DEVICE_HEADERS CONFIGURE_DEPENDS
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/devices/*.h)
file(GLOB AQUA_SESSION_HEADERS CONFIGURE_DEPENDS
        ${AQUA_PUBLIC_INCLUDE_DIR}/session/*.h)
file(GLOB AQUA_NET_HEADERS CONFIGURE_DEPENDS
        ${AQUA_PUBLIC_INCLUDE_DIR}/net/udp/*.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/net/control/*.h)
file(GLOB AQUA_RUNTIME_HEADERS CONFIGURE_DEPENDS
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/gating/*.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/runtime_state.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/packet_geometry.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/client_diagnostics_snapshot.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/server_diagnostics_snapshot.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/lead_trend.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/latency_ledger.h)
file(GLOB AQUA_SERVER_HEADERS CONFIGURE_DEPENDS
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/capture/*.h)
list(FILTER AQUA_SERVER_HEADERS EXCLUDE REGEX "/capture_state\\.h$")
list(FILTER AQUA_SERVER_HEADERS EXCLUDE REGEX "/sample_rate_converter\\.h$")
list(APPEND AQUA_SERVER_HEADERS
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/server_runtime.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/server_runtime_config.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/audio_network_dispatcher.h)
file(GLOB AQUA_CLIENT_HEADERS CONFIGURE_DEPENDS
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/playback/*.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/playback/playout/*.h)
list(FILTER AQUA_CLIENT_HEADERS EXCLUDE REGEX "/(playback_state|audio_stream_info)\\.h$")
list(APPEND AQUA_CLIENT_HEADERS
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/client_runtime.h
        ${AQUA_PUBLIC_INCLUDE_DIR}/runtime/client_runtime_config.h)
file(GLOB AQUA_DIAGNOSTICS_HEADERS CONFIGURE_DEPENDS
        ${AQUA_PUBLIC_INCLUDE_DIR}/diagnostics/*.h)

add_library(aqua_core_audio_base_headers INTERFACE)
target_link_libraries(aqua_core_audio_base_headers INTERFACE aqua_core_contracts)
target_sources(aqua_core_audio_base_headers INTERFACE ${AQUA_AUDIO_BASE_HEADERS})

add_library(aqua_core_foundation_headers INTERFACE)
target_link_libraries(aqua_core_foundation_headers INTERFACE aqua_core_contracts)
target_sources(aqua_core_foundation_headers INTERFACE ${AQUA_FOUNDATION_HEADERS})

add_library(aqua_core_media_headers INTERFACE)
target_link_libraries(aqua_core_media_headers INTERFACE
        aqua_core_audio_base_headers aqua_core_foundation_headers)
target_sources(aqua_core_media_headers INTERFACE ${AQUA_MEDIA_HEADERS})

add_library(aqua_core_capture_format_headers INTERFACE)
target_link_libraries(aqua_core_capture_format_headers INTERFACE
        aqua_core_audio_base_headers)
target_sources(aqua_core_capture_format_headers INTERFACE
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/capture/sample_rate_converter.h)

add_library(aqua_core_devices_headers INTERFACE)
target_link_libraries(aqua_core_devices_headers INTERFACE
        aqua_core_audio_base_headers aqua_core_foundation_headers)
target_sources(aqua_core_devices_headers INTERFACE ${AQUA_DEVICE_HEADERS})

add_library(aqua_core_audio_stream_headers INTERFACE)
target_link_libraries(aqua_core_audio_stream_headers INTERFACE
        aqua_core_audio_base_headers aqua_core_devices_headers)
target_sources(aqua_core_audio_stream_headers INTERFACE
        ${AQUA_PUBLIC_INCLUDE_DIR}/audio/playback/audio_stream_info.h)

add_library(aqua_core_session_headers INTERFACE)
target_link_libraries(aqua_core_session_headers INTERFACE
        aqua_core_audio_base_headers aqua_core_foundation_headers aqua_core_media_headers)
target_sources(aqua_core_session_headers INTERFACE ${AQUA_SESSION_HEADERS})

add_library(aqua_core_net_headers INTERFACE)
target_link_libraries(aqua_core_net_headers INTERFACE
        aqua_core_audio_base_headers aqua_core_foundation_headers
        aqua_core_media_headers aqua_core_session_headers)
target_sources(aqua_core_net_headers INTERFACE ${AQUA_NET_HEADERS})

add_library(aqua_core_runtime_headers INTERFACE)
target_link_libraries(aqua_core_runtime_headers INTERFACE
        aqua_core_audio_base_headers aqua_core_foundation_headers
        aqua_core_media_headers aqua_core_session_headers aqua_core_net_headers
        aqua_core_devices_headers aqua_core_audio_stream_headers)
target_sources(aqua_core_runtime_headers INTERFACE ${AQUA_RUNTIME_HEADERS})

add_library(aqua_core_server_headers INTERFACE)
target_link_libraries(aqua_core_server_headers INTERFACE
        aqua_core_runtime_headers aqua_core_audio_base_headers
        aqua_core_media_headers aqua_core_devices_headers
        aqua_core_capture_format_headers)
target_sources(aqua_core_server_headers INTERFACE ${AQUA_SERVER_HEADERS})

add_library(aqua_core_client_headers INTERFACE)
target_link_libraries(aqua_core_client_headers INTERFACE
        aqua_core_runtime_headers aqua_core_audio_base_headers
        aqua_core_media_headers aqua_core_devices_headers aqua_core_audio_stream_headers)
target_sources(aqua_core_client_headers INTERFACE ${AQUA_CLIENT_HEADERS})

add_library(aqua_core_diagnostics_headers INTERFACE)
target_link_libraries(aqua_core_diagnostics_headers INTERFACE
        aqua_core_runtime_headers aqua_core_audio_base_headers)
target_sources(aqua_core_diagnostics_headers INTERFACE ${AQUA_DIAGNOSTICS_HEADERS})

# ---- Foundation：日志与地址基础设施 ----
add_library(aqua_core_foundation STATIC
        src/logger/logger.cpp
        src/net/address/address_utils.cpp
        src/net/address/ip_family.cpp
        src/net/address/local_addresses.cpp
)
target_link_libraries(aqua_core_foundation PUBLIC
        aqua_core_foundation_headers
        asio::asio
        spdlog::spdlog
)
if (WIN32)
    # local_addresses：GetAdaptersAddresses（iphlpapi）；ws2_32 供 SOCKET_ADDRESS。
    target_link_libraries(aqua_core_foundation PRIVATE iphlpapi ws2_32)
endif ()

# ---- Media：编解码、块环、切分与格式转换 ----
add_library(aqua_core_media STATIC
        src/audio/codec/media_codec.cpp
        src/audio/buffer/audio_block_ring.cpp
        src/audio/buffer/stream_packetizer.cpp
        src/audio/format/pcm_format_converter.cpp
)
target_link_libraries(aqua_core_media
        PUBLIC aqua_core_media_headers
        PRIVATE aqua_core_foundation Opus::opus
)

# ---- Capture format：服务端 Opus 48k 采样率转换（唯一 SpeexDSP 消费者）----
if (TARGET SpeexDSP::speexdsp)
    add_library(aqua_core_capture_format STATIC
            src/audio/capture/sample_rate_converter.cpp
    )
    target_link_libraries(aqua_core_capture_format
            PUBLIC aqua_core_capture_format_headers
            PRIVATE aqua_core_foundation SpeexDSP::speexdsp
    )
endif ()

# ---- Session：会话身份、状态与流配置 ----
add_library(aqua_core_session STATIC
        src/session/session_manager.cpp
)
target_link_libraries(aqua_core_session PUBLIC
        aqua_core_session_headers
        aqua_core_foundation
        aqua_core_media
)

# ---- Net：UDP 数据面与控制协议 ----
add_library(aqua_core_net STATIC
        src/net/udp/udp_transport.cpp
        src/net/udp/network_frame.cpp
        src/net/udp/frame_assembler.cpp
        src/net/control/control_protocol.cpp
        src/net/control/stream_table.cpp
)
target_link_libraries(aqua_core_net PUBLIC
        aqua_core_net_headers
        aqua_core_foundation
        aqua_core_media
        aqua_core_session
)
if (WIN32)
    target_link_libraries(aqua_core_net PUBLIC ws2_32)
endif ()

# ---- Devices：设备枚举、轮询与平台后端 ----
add_library(aqua_core_devices STATIC
        src/audio/devices/audio_device_manager_factory.cpp
        src/audio/devices/device_set_poller.cpp
)
target_link_libraries(aqua_core_devices PUBLIC
        aqua_core_devices_headers
        aqua_core_foundation
)
if (WIN32)
    target_sources(aqua_core_devices PRIVATE
            src/audio/devices/wasapi/wasapi_device_manager.cpp
    )
    target_link_libraries(aqua_core_devices PUBLIC ole32)
endif ()
if (ANDROID)
    target_sources(aqua_core_devices PRIVATE
            src/audio/devices/aaudio/aaudio_device_manager.cpp
    )
endif ()
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(PIPEWIRE REQUIRED IMPORTED_TARGET libpipewire-0.3)
    target_sources(aqua_core_devices PRIVATE
            src/audio/devices/pipewire/pipewire_device_manager.cpp
    )
    target_link_libraries(aqua_core_devices PUBLIC PkgConfig::PIPEWIRE)
endif ()

# ---- Diagnostics：快照、字段块与紧凑渲染 ----
add_library(aqua_core_diagnostics STATIC
        src/diagnostics/snapshot_line.cpp
        src/diagnostics/snapshot_view.cpp
)
target_link_libraries(aqua_core_diagnostics
        PUBLIC aqua_core_diagnostics_headers
        PRIVATE aqua_core_client_headers
        aqua_core_foundation
        aqua_core_media
        aqua_core_session
        aqua_core_net
)

# ---- 公共核心门面：兼容既有消费者，逐步迁移到窄目标 ----
add_library(aqua_core_base INTERFACE)
target_link_libraries(aqua_core_base INTERFACE
        aqua_core_audio_base_headers
        aqua_core_foundation_headers
        aqua_core_media_headers
        aqua_core_devices_headers
        aqua_core_session_headers
        aqua_core_net_headers
        aqua_core_runtime_headers
        aqua_core_server_headers
        aqua_core_client_headers
        aqua_core_diagnostics_headers
        aqua_core_foundation
        aqua_core_media
        aqua_core_session
        aqua_core_net
        aqua_core_devices
        aqua_core_diagnostics
)

# ---- 服务端核心（音频源：采集 -> UDP 广播；开关 AQUA_BUILD_SERVER_CORE）----
if (AQUA_BUILD_SERVER_CORE)
    add_library(aqua_server_core STATIC
            src/net/control/control_server.cpp
            src/net/udp/udp_server.cpp
            src/audio/capture/audio_capture_factory.cpp
            src/audio/capture/capture_manager.cpp
            src/runtime/audio_network_dispatcher.cpp
            src/runtime/server_runtime_config.cpp
            src/runtime/server_runtime.cpp
            src/runtime/server_runtime_capture.cpp
            src/runtime/server_runtime_diagnostics.cpp
            src/runtime/server_runtime_reap.cpp
            src/runtime/server_runtime_switching.cpp
    )
    if (WIN32)
        target_sources(aqua_server_core PRIVATE
                src/audio/capture/wasapi/wasapi_audio_capture.cpp
        )
        target_link_libraries(aqua_server_core PUBLIC ole32 avrt winmm)
    endif ()
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_sources(aqua_server_core PRIVATE
                src/audio/capture/pipewire/pipewire_audio_capture.cpp
        )
    endif ()
    target_link_libraries(aqua_server_core PUBLIC
            aqua_core_server_headers
            aqua_core_foundation
            aqua_core_media
            aqua_core_session
            aqua_core_net
            aqua_core_devices
            aqua_core_diagnostics
    )
    if (TARGET aqua_core_capture_format)
        target_link_libraries(aqua_server_core PUBLIC aqua_core_capture_format)
    endif ()
endif ()

# ---- 客户端核心（音频汇：UDP 接收 -> 回放；开关 AQUA_BUILD_CLIENT_CORE）----
if (AQUA_BUILD_CLIENT_CORE)
    add_library(aqua_client_core STATIC
            src/net/control/control_client.cpp
            src/net/udp/udp_client.cpp
            src/audio/playback/playout/packet_store.cpp
            src/audio/playback/audio_playback_factory.cpp
            src/audio/playback/playback_manager.cpp

            src/audio/playback/playout/playout_controller.cpp
            src/audio/playback/playout/playout_conceal.cpp
            src/audio/playback/playout/playout_target.cpp
            src/audio/playback/playout/playout_recovery.cpp
            src/audio/playback/playout/playout_diagnostics.cpp
            src/audio/playback/playout/source_clock_tracker.cpp
            src/audio/playback/playout/playout_store_stage.cpp
            src/audio/playback/playout/jitter_estimator.cpp
            src/audio/playback/playout/rate_actuator.cpp
            src/audio/playback/playout/stream_resampler.cpp
            src/runtime/client_runtime_config.cpp
            src/runtime/client_runtime.cpp
            src/runtime/client_runtime_control.cpp
            src/runtime/client_runtime_diagnostics.cpp
            src/runtime/client_runtime_pull.cpp
            src/runtime/client_runtime_setup.cpp
    )
    if (WIN32)
        target_sources(aqua_client_core PRIVATE
                src/audio/playback/wasapi/wasapi_audio_playback.cpp
        )
        target_link_libraries(aqua_client_core PUBLIC ole32 avrt winmm)
    endif ()
    if (ANDROID)
        target_sources(aqua_client_core PRIVATE
                src/audio/playback/aaudio/aaudio_audio_playback.cpp
        )
        # AAudio playback backend 直接链 libaaudio（低延迟 native audio API）。
        target_link_libraries(aqua_client_core PUBLIC aaudio)
    endif ()
    if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_sources(aqua_client_core PRIVATE
                src/audio/playback/pipewire/pipewire_audio_playback.cpp
        )
    endif ()
    target_link_libraries(aqua_client_core PUBLIC
            aqua_core_client_headers
            aqua_core_foundation
            aqua_core_media
            aqua_core_session
            aqua_core_net
            aqua_core_devices
            aqua_core_diagnostics
    )
endif ()

# ---- 公共编译设置（核心实现目标共用）----
foreach (core_target IN ITEMS aqua_core_foundation aqua_core_media aqua_core_capture_format aqua_core_session aqua_core_net aqua_core_devices aqua_core_diagnostics aqua_server_core aqua_client_core)
    if (NOT TARGET ${core_target})
        continue()
    endif ()

    target_include_directories(${core_target} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src   # platform/backend internal headers
    )
    if (WIN32)
        target_compile_definitions(${core_target} PUBLIC
                _UNICODE UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00
        )
    endif ()
    # 三个调试日志开关对所有 core 目标生效（各 TU 按需取用，未定义的经源文件
    # #ifndef 兜底为 0）。SERVER_RT：server 音频实时链（采集回调/packetizer/
    # paced dispatcher/broadcast）；CLIENT_RT：client 音频实时链（playout pull/decide、
    # 播放回调）；CLIENT_PLAYOUT_TARGET：playout target 控制面决策。Release 预设
    # 三者都关（RT 契约 + 日志量）。RT指的是Real-time Thread.
    if (AQUA_SERVER_RT_DEBUG_LOG)
        target_compile_definitions(${core_target} PRIVATE AQUA_SERVER_RT_DEBUG_LOG=1)
    endif ()
    if (AQUA_CLIENT_RT_DEBUG_LOG)
        target_compile_definitions(${core_target} PRIVATE AQUA_CLIENT_RT_DEBUG_LOG=1)
    endif ()
    if (AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG)
        target_compile_definitions(${core_target} PRIVATE AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG=1)
    endif ()

    # 编译警告级别：MSVC /W4，其它平台 -Wall -Wextra -Wpedantic。
    # 第三方库头（asio/spdlog/opus/speexdsp）按 SYSTEM 包含，抑制外部警告，
    # 只对本项目源码开高警告。
    if (MSVC)
        target_compile_options(${core_target} PRIVATE /W4)
    else ()
        target_compile_options(${core_target} PRIVATE -Wall -Wextra -Wpedantic)
    endif ()
endforeach ()

# WASAPI Device backend 已按平台加入 aqua_core_base；Capture backend 进入 server core。
# src/audio/public/wasapi/wasapi_com.h 是 Windows Audio backends 共用的 private COM-apartment RAII helper。

# ---- C API 共享库（client 侧稳定 C 边界，只服务 Android/JNI）----
# 产物名统一为 aqua（libaqua.so / aqua.dll）；Android 交叉编译后拷贝进
# app 工程 jniLibs；Windows host 仅构建 DLL 并运行冒烟测试。
if (AQUA_BUILD_C_API)
    add_library(aqua_capi SHARED
            src/c_api/aqua_capi.cpp
    )
    target_link_libraries(aqua_capi PRIVATE
            aqua_client_core
    )
    # 头文件经 INTERFACE 传播给消费者（JNI 侧 / 测试）。
    target_include_directories(aqua_capi PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    set_target_properties(aqua_capi PROPERTIES
            OUTPUT_NAME aqua
            # 产物固定到 <build>/bin：Windows preset 按配置平铺；单配置生成器不变，
            # host 侧与测试 exe 同目录，
            # 依赖 DLL 由 vcpkg applocal 就地拷贝；Android 侧为
            # cmake_build/<preset>/bin/libaqua.so，供同步脚本直接取用。
            LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
            RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin
    )
    if (WIN32)
        # The Windows presets use a flat runtime output directory for each
        # build tree; per-config properties suppress Visual Studio's default
        # bin/Debug and bin/Release suffixes.
        set_target_properties(aqua_capi PROPERTIES
                RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_BINARY_DIR}/bin
                RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_BINARY_DIR}/bin
        )
        # C 接口无 __declspec(dllexport) 注解，按符号全导出（仅 C 函数，安全）。
        set_target_properties(aqua_capi PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
    endif ()
    if (ANDROID)
        # Android JNI 桥（动态注册，映射 com.aquawius.aqua.native.AquaNative）。
        target_sources(aqua_capi PRIVATE
                src/c_api/android/jni/aqua_jni.cpp
        )
        # aaudio 已由 aqua_client_core PUBLIC 传递；这里补 logcat
        # （spdlog android sink 需要 liblog）。
        target_link_libraries(aqua_capi PRIVATE log)
    endif ()
endif ()

# ---- 测试 ----
if (AQUA_BUILD_TEST)
    # net 测试同时使用 server 与 client 两端，二者缺一则跳过测试。
    if (AQUA_BUILD_SERVER_CORE AND AQUA_BUILD_CLIENT_CORE)
        add_subdirectory(tests)
    else ()
        message(WARNING
                "AQUA_BUILD_TEST is ON but a core is disabled (server/client); tests skipped")
    endif ()
endif ()
