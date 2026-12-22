#!/usr/bin/env bash
# 构建 Android native 库并同步到 per-buildType jniLibs（根 CMake + vcpkg 交叉编译，Gradle 只打包）。
#
# 前置：
#   - ANDROID_NDK_HOME 指向已安装的 Android NDK（r29+；需原生提供 std::jthread）
#   - VCPKG_ROOT 指向已完成 bootstrap 的 vcpkg 检出
#   - cmake / ninja 在 PATH 中
# 用法（在任意目录执行均可）：
#   bash aqua_app/aqua_android/build_android.sh
#   bash aqua_app/aqua_android/build_android.sh --skip-debug
#   bash aqua_app/aqua_android/build_android.sh --skip-release
#   bash aqua_app/aqua_android/build_android.sh --clean-vcpkg
#
# 产物（AGP 按 buildType 各取一份；libc++_shared.so 共享放 main）：
#   aqua_app/aqua_android/app/src/debug/jniLibs/arm64-v8a/libaqua.so
#   aqua_app/aqua_android/app/src/release/jniLibs/arm64-v8a/libaqua.so
#   aqua_app/aqua_android/app/src/main/jniLibs/arm64-v8a/libc++_shared.so
# 之后在 aqua_app/aqua_android 下执行 ./gradlew testDebugUnitTest assembleDebug 或
# ./gradlew assembleRelease 打包 APK。
#
# 三个库都会 llvm-strip --strip-debug 去掉 DWARF 调试信息；完整符号仍保留在
# cmake_build/android-arm64-{debug,release}/bin/libaqua.so，需要行号时离线还原。

set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
app_dir="$script_dir"
root="$(cd -- "$script_dir/../.." && pwd)"

skip_debug=0
skip_release=0
clean_vcpkg=0

usage() {
    sed -n '2,/^$/p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
}

for arg in "$@"; do
    case "$arg" in
    --skip-debug)
        skip_debug=1
        ;;
    --skip-release)
        skip_release=1
        ;;
    --clean-vcpkg)
        clean_vcpkg=1
        ;;
    -h | --help)
        usage
        exit 0
        ;;
    *)
        echo "unknown argument: $arg (try --help)" >&2
        exit 2
        ;;
    esac
done

if [[ "$skip_debug" -eq 1 && "$skip_release" -eq 1 ]]; then
    echo "nothing to build: --skip-debug and --skip-release are both set" >&2
    exit 2
fi

if [[ -z "${ANDROID_NDK_HOME:-}" ]]; then
    echo "ANDROID_NDK_HOME is not set" >&2
    exit 1
fi
if [[ ! -f "$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" ]]; then
    echo "ANDROID_NDK_HOME does not point at an Android NDK: $ANDROID_NDK_HOME" >&2
    exit 1
fi
if [[ -z "${VCPKG_ROOT:-}" ]]; then
    echo "VCPKG_ROOT is not set" >&2
    exit 1
fi
if [[ ! -f "$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" ]]; then
    echo "VCPKG_ROOT does not contain scripts/buildsystems/vcpkg.cmake: $VCPKG_ROOT" >&2
    exit 1
fi

if command -v cmake >/dev/null 2>&1; then
    :
else
    echo "cmake not found in PATH" >&2
    exit 1
fi
if command -v ninja >/dev/null 2>&1; then
    :
else
    echo "ninja not found in PATH (android presets use the Ninja generator)" >&2
    exit 1
fi

prebuilt_root="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt"
if [[ -n "${ANDROID_NDK_HOST_TAG:-}" ]]; then
    ndk_host_tag="$ANDROID_NDK_HOST_TAG"
elif [[ -d "$prebuilt_root/linux-x86_64" ]]; then
    ndk_host_tag="linux-x86_64"
elif [[ -d "$prebuilt_root/darwin-x86_64" ]]; then
    ndk_host_tag="darwin-x86_64"
elif [[ -d "$prebuilt_root/darwin-arm64" ]]; then
    ndk_host_tag="darwin-arm64"
else
    echo "no supported NDK host toolchain under $prebuilt_root (set ANDROID_NDK_HOST_TAG to override)" >&2
    exit 1
fi
if [[ ! -d "$prebuilt_root/$ndk_host_tag" ]]; then
    echo "NDK host toolchain directory not found: $prebuilt_root/$ndk_host_tag" >&2
    exit 1
fi

llvm_strip="$prebuilt_root/$ndk_host_tag/bin/llvm-strip"
if [[ ! -x "$llvm_strip" ]]; then
    echo "warning: llvm-strip not found, skipping strip: $llvm_strip" >&2
    llvm_strip=""
fi

build_native() {
    local preset="$1"
    local -a configure_args=(--preset "$preset")
    if [[ "$clean_vcpkg" -eq 1 ]]; then
        configure_args+=(-DVCPKG_INSTALL_OPTIONS=--clean-after-build)
    fi
    (cd "$root" && cmake "${configure_args[@]}")
    cmake --build "$root/cmake_build/$preset" --target aqua_capi
}

strip_native() {
    local lib="$1"
    if [[ -n "$llvm_strip" ]]; then
        "$llvm_strip" --strip-debug "$lib"
    fi
}

install_lib() {
    local src="$1"
    local dst_dir="$2"
    if [[ ! -f "$src" ]]; then
        echo "built library not found: $src" >&2
        exit 1
    fi
    mkdir -p "$dst_dir"
    local dst="$dst_dir/libaqua.so"
    cp -f "$src" "$dst"
    strip_native "$dst"
}

if [[ "$skip_release" -eq 1 ]]; then
    echo "warning: 跳过 release：src/release/jniLibs 里的 libaqua.so 保持旧版本。改过 JNI 接口后打包 release 会因找不到 native 方法而崩溃，请重新运行本脚本（不带 --skip-release）。" >&2
fi
if [[ "$skip_debug" -eq 1 ]]; then
    echo "warning: 跳过 debug：src/debug/jniLibs 里的 libaqua.so 保持旧版本。同上，改过 JNI 接口后不要用旧的 debug 库装机。" >&2
fi

if [[ "$skip_debug" -eq 0 ]]; then
    build_native "android-arm64-debug"
    install_lib "$root/cmake_build/android-arm64-debug/bin/libaqua.so" \
        "$app_dir/app/src/debug/jniLibs/arm64-v8a"
fi

if [[ "$skip_release" -eq 0 ]]; then
    build_native "android-arm64-release"
    install_lib "$root/cmake_build/android-arm64-release/bin/libaqua.so" \
        "$app_dir/app/src/release/jniLibs/arm64-v8a"
fi

cxx_shared="$prebuilt_root/$ndk_host_tag/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
main_libs="$app_dir/app/src/main/jniLibs/arm64-v8a"
mkdir -p "$main_libs"
if [[ ! -f "$cxx_shared" ]]; then
    echo "libc++_shared.so not found at: $cxx_shared" >&2
    exit 1
fi
cp -f "$cxx_shared" "$main_libs/libc++_shared.so"
strip_native "$main_libs/libc++_shared.so"

echo "Done. Native libs:"
find "$app_dir/app/src" -type f -name '*.so' -exec ls -lh {} +
