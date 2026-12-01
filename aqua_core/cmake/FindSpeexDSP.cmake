# FindSpeexDSP.cmake
#
# speexdsp 1.2.1 的 vcpkg 端口**不导出 CMake config 包**（没有 speexdspConfig.cmake）：
# 它只安装 header（include/speex/）、库（lib/speexdsp.lib 或 libspeexdsp.a）和一个
# pkg-config 文件（lib/pkgconfig/speexdsp.pc）。所以 find_package(speexdsp CONFIG)
# 在任何平台上都会失败，必须自己找。
#
# 查找顺序：
#   1. pkg-config（Linux / macOS / Android 的 vcpkg 端口会生成 .pc）；
#   2. 回退到 find_path / find_library（Windows 的 vcpkg 端口通常没有 pkg-config）。
#
# 提供 IMPORTED 目标 SpeexDSP::speexdsp。
#
# 注意：Windows 动态三元组下库文件是 speexdsp.lib、DLL 是 libspeexdsp.dll
# （名字不一致是上游 CMakeLists 的 RUNTIME_OUTPUT_NAME 造成的，不是我们的问题）。

find_package(PkgConfig QUIET)
if (PkgConfig_FOUND)
    pkg_check_modules(PC_SPEEXDSP QUIET speexdsp)
endif ()

find_path(SPEEXDSP_INCLUDE_DIR
        NAMES speex/speex_resampler.h
        HINTS ${PC_SPEEXDSP_INCLUDE_DIRS}
        PATH_SUFFIXES include)

find_library(SPEEXDSP_LIBRARY
        NAMES speexdsp libspeexdsp
        HINTS ${PC_SPEEXDSP_LIBRARY_DIRS}
        PATH_SUFFIXES lib lib64)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(SpeexDSP
        REQUIRED_VARS SPEEXDSP_LIBRARY SPEEXDSP_INCLUDE_DIR
        VERSION_VAR PC_SPEEXDSP_VERSION)

if (SpeexDSP_FOUND AND NOT TARGET SpeexDSP::speexdsp)
    add_library(SpeexDSP::speexdsp UNKNOWN IMPORTED)
    set_target_properties(SpeexDSP::speexdsp PROPERTIES
            IMPORTED_LOCATION "${SPEEXDSP_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${SPEEXDSP_INCLUDE_DIR}")
endif ()

mark_as_advanced(SPEEXDSP_INCLUDE_DIR SPEEXDSP_LIBRARY)
