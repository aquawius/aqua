# 构建 Android native 库并同步到 per-buildType jniLibs（根 CMake + vcpkg 交叉编译，Gradle 只打包）。
#
# 前置：ANDROID_NDK_HOME 已设置；vcpkg 已安装 arm64-android 依赖（首次由 preset 触发）。
# 用法（在仓库根目录）：powershell -ExecutionPolicy Bypass -File aqua_app/aqua_android/build_android.ps1
#   -SkipDebug   跳过 debug 构建（只更新 release 库）
#   -SkipRelease 跳过 release 构建（只更新 debug 库）
#   -CleanVcpkg  让 vcpkg 每装完一个 port 就删掉 buildtrees（CI 冷编译省磁盘用）
#
# 产物（AGP 按 buildType 各取一份；libc++_shared.so 共享放 main）：
#   aqua_app/aqua_android/app/src/debug/jniLibs/arm64-v8a/libaqua.so     ← Debug
#   aqua_app/aqua_android/app/src/release/jniLibs/arm64-v8a/libaqua.so   ← Release
#   aqua_app/aqua_android/app/src/main/jniLibs/arm64-v8a/libc++_shared.so
# 之后在 aqua_app/aqua_android 下用 Android Studio 或 .\gradlew.bat assembleDebug / assembleRelease 打包 APK。
#
# 注：三个库都会 llvm-strip --strip-debug 去掉 DWARF 调试信息，让 APK 体积大幅缩小；
# 完整符号仍保留在 cmake_build/android-arm64-{debug,release}/bin/libaqua.so，需要行号时离线还原。
# 注意 libc++_shared.so 由本脚本 strip，而不是指望 AGP 的 stripDebugDebugSymbols：
# android {} 未声明 ndkVersion 时 AGP 按自己内置的默认 NDK 版本找 llvm-strip，找不到就
# 静默"原样打包"（构建日志只有一条 warning），届时 APK 会白背 7.6MB 调试信息。

param(
    [switch]$SkipDebug,
    [switch]$SkipRelease,
    [switch]$CleanVcpkg
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)   # D:\coding\aqua
$appDir = $PSScriptRoot   # aqua_app\aqua_android

if ([string]::IsNullOrWhiteSpace($env:ANDROID_NDK_HOME))
{
    throw "ANDROID_NDK_HOME is not set"
}
if ([string]::IsNullOrWhiteSpace($env:VCPKG_ROOT))
{
    throw "VCPKG_ROOT is not set"
}
if ($SkipDebug -and $SkipRelease)
{
    throw "nothing to build: -SkipDebug and -SkipRelease are both set"
}

function Build-Native([string]$Preset)
{
    # 原生命令的退出码不会触发 $ErrorActionPreference='Stop'，必须显式检查，
    # 否则 configure/build 失败后仍会去拷贝一个不存在（或过期的）libaqua.so。
    $configureArgs = @('--preset', $Preset)
    if ($CleanVcpkg)
    {
        $configureArgs += '-DVCPKG_INSTALL_OPTIONS=--clean-after-build'
    }
    Push-Location $root
    try
    {
        cmake @configureArgs
        $configureExit = $LASTEXITCODE
    }
    finally
    {
        Pop-Location
    }
    if ($configureExit -ne 0)
    {
        throw "cmake configure failed for preset '$Preset' (exit $configureExit)"
    }
    cmake --build "$root/cmake_build/$Preset" --target aqua_capi
    if ($LASTEXITCODE -ne 0)
    {
        throw "cmake build failed for preset '$Preset' (exit $LASTEXITCODE)"
    }
}

function Strip-Native([string]$Lib)
{
    if ($env:ANDROID_NDK_HOME)
    {
        $llvmStrip = Join-Path $env:ANDROID_NDK_HOME "toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-strip.exe"
        if (Test-Path $llvmStrip)
        {
            & $llvmStrip --strip-debug $Lib
            if ($LASTEXITCODE -ne 0)
            {
                throw "llvm-strip failed for '$Lib' (exit $LASTEXITCODE)"
            }
        }
        else
        {
            Write-Warning "llvm-strip not found, skipping strip: $llvmStrip"
        }
    }
}

# 跳过 flavor 时，那一边的 jniLibs 保持**上一次**构建的 .so。危险点不在体积，而在
# 符号：Kotlin 侧新增的 native 方法在旧 .so 里不存在，装机后第一次调用就是
# UnsatisfiedLinkError（整进程崩溃，不是可捕获的返回值）。所以只要动过 JNI 接口，
# 打包前必须两个 flavor 都重建。
if ($SkipRelease)
{
    Write-Warning "跳过 release：src/release/jniLibs 里的 libaqua.so 保持旧版本。改过 JNI 接口后打包 release 会因找不到 native 方法而崩溃，请重新运行本脚本（不带 -SkipRelease）。"
}
if ($SkipDebug)
{
    Write-Warning "跳过 debug：src/debug/jniLibs 里的 libaqua.so 保持旧版本。同上，改过 JNI 接口后不要用旧的 debug 库装机。"
}

# 1. debug 库 → src/debug/jniLibs（开发装机用，strip 后体积小、安装快）
if (-not $SkipDebug)
{
    Build-Native "android-arm64-debug"
    $dst = Join-Path $appDir "app/src/debug/jniLibs/arm64-v8a"
    New-Item -ItemType Directory -Force -Path $dst | Out-Null
    $lib = Join-Path $dst "libaqua.so"
    Copy-Item (Join-Path $root "cmake_build/android-arm64-debug/bin/libaqua.so") $lib -Force
    Strip-Native $lib
}

# 2. release 库 → src/release/jniLibs（发布 APK 用）
if (-not $SkipRelease)
{
    Build-Native "android-arm64-release"
    $dst = Join-Path $appDir "app/src/release/jniLibs/arm64-v8a"
    New-Item -ItemType Directory -Force -Path $dst | Out-Null
    $lib = Join-Path $dst "libaqua.so"
    Copy-Item (Join-Path $root "cmake_build/android-arm64-release/bin/libaqua.so") $lib -Force
    Strip-Native $lib
}

# 3. libc++_shared.so → main（两个 buildType 共用；ANDROID_STL=c++_shared 需随 APK 打包）
$ndk = $env:ANDROID_NDK_HOME
if (-not $ndk)
{
    throw "ANDROID_NDK_HOME is not set"
}
$cxxShared = Join-Path $ndk "toolchains/llvm/prebuilt/windows-x86_64/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so"
$mainLibs = Join-Path $appDir "app/src/main/jniLibs/arm64-v8a"
New-Item -ItemType Directory -Force -Path $mainLibs | Out-Null
if (Test-Path $cxxShared)
{
    Copy-Item $cxxShared $mainLibs -Force
    # 第三方库同样要 strip。AGP 的 stripDebugDebugSymbols 需要能定位到 NDK：
    # android {} 未声明 ndkVersion 时，AGP 用**它内置的默认版本**去找 llvm-strip，
    # 机器上装的若是别的版本就找不到 —— 任务静默退化为"原样打包"，只在构建日志里
    # 留一条 warning。本脚本不依赖那个默认值：与 libaqua.so 用同一把 llvm-strip。
    # 实测：libc++_shared.so 9.49MB → 1.87MB（省 7.6MB；debug/release APK 都背这份）。
    $cxxLib = Join-Path $mainLibs "libc++_shared.so"
    Strip-Native $cxxLib
}
else
{
    throw "libc++_shared.so not found at: $cxxShared"
}

Write-Host "Done. Native libs:"
Get-ChildItem (Join-Path $appDir "app/src") -Recurse -Filter *.so |
        Select-Object FullName, @{ N = 'MB'; E = { [math]::Round($_.Length / 1MB, 1) } }
