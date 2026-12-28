# Aqua 构建与发布

本文描述当前仓库真实的构建、打包与发版方式。权威来源是 `CMakeLists.txt`、
`CMakePresets.json`、`vcpkg.json`、`aqua_core/CMakeLists.txt`、`aqua_app/CMakeLists.txt`、
`aqua_app/aqua_android/build_android.ps1`、`aqua_app/aqua_android/build_android.sh` 与 `.github/workflows/`；本文解释它们，不另造一套参数。若与代码、CMake 或 CI
冲突，一律以后者为准。

Windows 使用 WASAPI，Linux 使用 PipeWire，均支持采集和播放。Android 使用 AAudio，仅支持播放。
macOS preset 暂无音频后端。Linux 环境和发布说明见 [linux.md](linux.md)。

## 1. 工具链与前置环境

| 组件    | 要求                    | 说明                                                                                                                |
|---------|-------------------------|---------------------------------------------------------------------------------------------------------------------|
| C++     | C++23                   | `CMAKE_CXX_STANDARD 23`、`CXX_EXTENSIONS OFF`；MSVC 用 `/utf-8 /W4`，其余 `-Wall -Wextra -Wpedantic`                |
| CMake   | 4.2+                    | 根 `CMakeLists.txt` 的 `cmake_minimum_required(VERSION 4.2)`；CI 钉 4.4.5                                           |
| Windows | Visual Studio 2026      | preset 写死 generator `Visual Studio 18 2026`（x64）；需 C++ 桌面工作负载                                           |
| Ninja   | 仅 Ninja preset 需要    | Linux/macOS/Android preset 使用；CI 钉 1.13.2                                                                       |
| vcpkg   | manifest 模式           | 必须能经 `VCPKG_ROOT` 找到 `scripts/buildsystems/vcpkg.cmake`                                                       |
| Git     | 可选                    | configure 时探测短哈希；找不到或非 git 检出时回退 `unknown`                                                         |
| Android | JDK + Android SDK + NDK | `ANDROID_NDK_HOME` 必须由调用方设置；Gradle 打包需要 `ANDROID_HOME` 或 `local.properties` 的 `sdk.dir`，SDK 需满足 app 的 `compileSdk 37.2`（`minorApiLevel=2`）与 `build-tools 37.0.0`；CI 用 JDK 25；NDK 版本不在脚本/预设里硬编码 |

本地环境变量示例（值按本机填写）：

```powershell
$env:VCPKG_ROOT = "<vcpkg-root>"
$env:ANDROID_NDK_HOME = "<ndk-root>"
$env:ANDROID_HOME = "<android-sdk-root>"
```

```sh
export VCPKG_ROOT=/实际路径/vcpkg
export ANDROID_NDK_HOME=/实际路径/android-ndk
export ANDROID_HOME=/实际路径/android-sdk
```

`VCPKG_ROOT` 必须指向已完成 bootstrap 的 vcpkg 检出。manifest 模式下依赖按
`<build>/vcpkg_installed/<triplet>` 缓存，不需要在 preset 里指定 `VCPKG_INSTALLED_DIR` 或
`VCPKG_MANIFEST_DIR`。

## 2. 依赖模型

依赖清单位于 `vcpkg.json`，全部为 manifest 依赖：

| 依赖                                               | 用途                    | 备注                                         |
|----------------------------------------------------|-------------------------|----------------------------------------------|
| `spdlog`                                           | 日志后端                | 所有 target                                  |
| `cxxopts`                                          | CLI 参数解析            | 仅桌面 CLI/GUI；Android 不安装               |
| `opus`                                             | Opus 编解码             | 编码/解码                                    |
| `asio`                                             | TCP/UDP、定时器、strand | 控制面与数据面                               |
| `speexdsp`                                         | 服务端采集 SRC         | 仅 `server` feature；客户端/Android 不安装   |
| `gtest`                                            | 测试                    | `tests` feature，`AQUA_BUILD_TEST=ON` 时需要 |
| `imgui`（`sdl3-binding`、`sdl3-renderer-binding`） | 桌面 GUI                | `gui` feature，仅 Windows/Linux/macOS        |
| `sdl3`                                             | 桌面 GUI 窗口/渲染      | `gui` feature，仅 Windows/Linux/macOS        |

关键事实：

- **没有 gRPC / protobuf / abseil 依赖。** 控制面是项目自有的 TCP 二进制协议（v1），
  `aqua_core/CMakeLists.txt` 里没有 proto 生成，也没有 `aqua_proto` target。
- `speexdsp` 的 vcpkg port 不导出 CMake config，项目在 `aqua_core/cmake/FindSpeexDSP.cmake`
  里自带 Find 模块；因此 `find_package(SpeexDSP REQUIRED)` 走模块模式。它只被
  `aqua_core_capture_format`（服务端 Opus 48 kHz 采集 SRC）链接，放在 manifest feature
  `server` 中，Android client-only 构建不安装、不链接。
- GUI 依赖独立：`imgui` / `sdl3` 只在 manifest feature `gui` 中声明，桌面 preset 的
  `VCPKG_MANIFEST_FEATURES` 为 `tests;gui;server`，configure 时自动安装。 **只关
  `AQUA_BUILD_GUI` 而不同时把 feature 关掉，vcpkg 仍会安装这两个依赖**；保留服务端构建
  时彻底跳过 GUI 依赖要两个开关一起传：

  ```powershell
  cmake --preset windows-x64-debug -DAQUA_BUILD_GUI=OFF -DVCPKG_MANIFEST_FEATURES="tests;server"
  ```

- Android preset 把 `VCPKG_MANIFEST_FEATURES` 置空且 `AQUA_BUILD_SERVER_CORE=OFF`，不构建
  GUI、服务端与测试依赖，因此也不会拉取 `speexdsp`。

### 2.1 vcpkg baseline

`vcpkg.json` 的 `builtin-baseline` 是 **依赖图基线**，与同一文件里的项目 `version` 字段是两件不同的事。基线一变，所有
preset 的 `vcpkg_installed` 都要按新 ABI 重装/重编；换 Visual Studio 也会让编译器哈希变化，使二进制缓存整体失效。因此：

- 基线更新应当是 **独立提交**，并在全部桌面 Debug/Release preset 上全量构建 + 全量 ctest 之后才能合并；
- 只升级单个 port 时用 `vcpkg.json` 的 `overrides`，不要整体换基线；
- 不要把 `vcpkg_installed/` 的内容当成可提交产物，也不要手工修补其中的文件。

CI 使用 `.github/actions/setup-vcpkg` 的 files 二进制缓存，并在 Configure 成功后显式保存； Windows 与 Android 使用不同缓存
key，Android 交叉编译还会复用 Windows host 依赖缓存。这些是 CI 的加速手段，不改变依赖闭包。

## 3. Preset 与标准命令

`CMakePresets.json` 提供一个隐藏的 `base` 与 8 个 configure/build preset、6 个 test preset：

| Preset                  | 生成器                       | Triplet         | 关键配置                                                                                       |
|-------------------------|------------------------------|-----------------|------------------------------------------------------------------------------------------------|
| `windows-x64-debug`     | Visual Studio 18 2026（x64） | `x64-windows`   | Debug；三个调试日志宏 ON；`AQUA_BUILD_C_API=ON`                                                |
| `windows-x64-release`   | Visual Studio 18 2026（x64） | `x64-windows`   | Release；三个调试日志宏 OFF；`AQUA_BUILD_C_API=ON`                                             |
| `linux-x64-debug`       | Ninja Multi-Config           | `x64-linux`     | Debug；PipeWire；C API 默认 OFF                                                              |
| `linux-x64-release`     | Ninja Multi-Config           | `x64-linux`     | Release；PipeWire；C API 默认 OFF                                                              |
| `macos-arm64-debug`     | Ninja Multi-Config           | `arm64-osx`     | Debug；无音频后端；C API 默认 OFF                                                              |
| `macos-arm64-release`   | Ninja Multi-Config           | `arm64-osx`     | Release；无音频后端；C API 默认 OFF                                                            |
| `android-arm64-debug`   | Ninja                        | `arm64-android` | `arm64-v8a` / `android-28` / `c++_shared`；tests/apps/server OFF；C API ON；feature 置空；调试日志 ON |
| `android-arm64-release` | Ninja                        | `arm64-android` | 同上，调试日志 OFF                                                                             |

`base`（隐藏）统一设置：`binaryDir = cmake_build/${presetName}`、vcpkg toolchain、 C++23、`AQUA_BUILD_TEST=ON`、
`CMAKE_EXPORT_COMPILE_COMMANDS=ON`、
`VCPKG_FEATURE_FLAGS=manifests`、`VCPKG_MANIFEST_FEATURES=tests;gui;server`。

`test preset` 只有 Windows / Linux / macOS 的 Debug/Release 共 **6** 个； **Android 没有 test preset**。Android 两个
preset 也没有 `condition`，在任何主机上都可见，但实际依赖
`ANDROID_NDK_HOME` 与 NDK 工具链。

标准命令（以 Windows Debug 为例）：

```powershell
cmake --preset windows-x64-debug
cmake --build --preset windows-x64-debug --parallel
ctest --preset windows-x64-debug
```

Release 把 `debug` 换成 `release`。也可以直接指定构建目录（与根 README 的写法等价）：

```powershell
cmake --build cmake_build/windows-x64-debug --config Debug
ctest --test-dir cmake_build/windows-x64-debug --build-config Debug --output-on-failure
```

注意事项：

- **preset 改动后必须重新 `cmake --preset <name>`。** `cmake --build` 只会重跑 configure 并沿用缓存；只改
  `CMakePresets.json` 不会自动生效。
- `ctest --preset` 已带 configuration，不再需要 `-C`；用 `--test-dir` 的写法才需要
  `--build-config`/`-C`。
- 测试的完整矩阵、并行运行与过滤方式见 [testing.md](testing.md)。
- **不跑全库 clang-format。** `.clang-format` 只描述仓库既有风格（clang-format **22.1.3**，随 VS 18 的 LLVM 工具链安装，不在
  PATH），不是统一改格式的开关：全库格式化会打散手写 include 分组、注释断行与行尾对齐，破坏后续切片的可审性。只允许对
  **单个文件**格式化，且先确认该文件零残余（`--output-replacements-xml` 输出为空）再 `-i`：
  ```powershell
  & 'C:\Program Files\Microsoft Visual Studio\18\Professional\VC\Tools\Llvm\x64\bin\clang-format.exe' `
      --output-replacements-xml aqua_core/src/foo.cpp
  ```
  已知无法用配置消除的残余（不要为它们改代码）：空 braced-init `{}` 会被写成 `{ }`；
  `ColumnLimit: 0` 下单行 enum 会被拆成多行；手工缩进的注释续行会被拉回代码缩进。另外 `aqua_core/include/aqua/**`
  中仍有极少数文件是混合行尾，格式化前先统一行尾。

Android 不走通用 preset 命令行，而是由脚本先构建 `aqua_capi`：

```powershell
# Windows
powershell -ExecutionPolicy Bypass -File aqua_app/aqua_android/build_android.ps1
```

```sh
# Linux / macOS
bash aqua_app/aqua_android/build_android.sh
```

脚本内部仍然调用 `cmake --preset android-arm64-debug` / `android-arm64-release`，再
`cmake --build <build-dir> --target aqua_capi`。

## 4. 目标、开关与目录布局

### 4.1 工程布局

```text
aqua/
├── CMakeLists.txt              # AQUA_VERSION、全局选项、core/apps 入口
├── CMakePresets.json           # configure/build/test preset
├── vcpkg.json                  # manifest 依赖、项目 version、baseline
├── aqua_core/
│   ├── CMakeLists.txt          # 三个静态 core 库 + aqua_capi + 测试
│   ├── include/aqua/           # 公共头（含 version.h.in）
│   ├── src/                    # 按模块实现；平台后端在 src/audio/{capture,playback}/
│   ├── cmake/                  # FindSpeexDSP 等项目自带模块
│   └── tests/                  # GTest 目标（audio / net / diagnostics / logger / c_api）
├── aqua_app/
│   ├── cli/                    # aqua_server_cli / aqua_client_cli + parser
│   ├── gui/                    # aqua_client_gui / aqua_server_gui（Dear ImGui + SDL3）
│   ├── tests/                  # CLI 与 Core 的契约测试
│   ├── tools/udp_impair/       # host-only UDP 损伤代理（不是产品数据路径）
│   └── aqua_android/           # Gradle 工程 + build_android.ps1 / build_android.sh
├── .github/workflows/          # CI / Release
└── cmake_build/                # 生成物（不提交）
```

### 4.2 CMake 目标

| 目标                                                                                      | 内容                                                                                                                      | 说明                                                                            |
|-------------------------------------------------------------------------------------------|---------------------------------------------------------------------------------------------------------------------------|---------------------------------------------------------------------------------|
| `aqua_core_contracts`                                                                     | 公共 include 根与生成版本头                                                                                               | INTERFACE；不拥有实现；物理根保持 `<aqua/...>` 源码兼容                         |
| `aqua_core_*_headers`                                                                     | audio_base / foundation / media / capture_format / devices / audio_stream / session / net / runtime / server / client / diagnostics 模块头 | INTERFACE；显式声明单向 DAG，模块边界由 include boundary 契约约束               |
| `aqua_core_foundation`                                                                    | logger / address                                                                                                          | 静态库；链接 `aqua_core_foundation_headers`、Asio、spdlog                       |
| `aqua_core_media`                                                                         | codec / block ring / packetizer / PCM 格式转换                                                                            | 静态库；链接 `aqua_core_media_headers`；Opus 为私有依赖                         |
| `aqua_core_capture_format`                                                                | 服务端采集 SRC（`SampleRateConverter` / SpeexDSP，头文件在 `audio/capture/`）                                             | 静态库；链接 `aqua_core_capture_format_headers`；仅 `server` feature 安装 SpeexDSP，由 `aqua_server_core` 私有链入 |
| `aqua_core_session`                                                                       | SessionManager / StreamProfile                                                                                            | 静态库；依赖 foundation/media                                                   |
| `aqua_core_net`                                                                           | UDP transport / frame / assembler / control protocol / stream table                                                       | 静态库；依赖 foundation/media/session                                           |
| `aqua_core_devices`                                                                       | 设备枚举、轮询、WASAPI/AAudio manager                                                                                     | 静态库；按平台加入后端                                                          |
| `aqua_core_diagnostics`                                                                   | snapshot / field block / compact renderer                                                                                 | 静态库；头目标依赖 runtime/common，渲染实现私有依赖 client 头                   |
| `aqua_core_base`                                                                          | 上述窄目标的兼容聚合                                                                                                      | INTERFACE 门面；存量消费者逐步迁移                                              |
| `aqua_server_core`                                                                        | ControlServer / UdpServer / capture / CaptureManager / dispatcher / ServerRuntime                                         | 只在 `AQUA_BUILD_SERVER_CORE=ON` 时定义                                         |
| `aqua_client_core`                                                                        | ControlClient / UdpClient / PacketStore / PlayoutController / playback / PlaybackManager / ClientRuntime                  | 只在 `AQUA_BUILD_CLIENT_CORE=ON` 时定义；Android 额外链 `aaudio`                |
| `aqua_cli_parser_client` / `aqua_cli_parser_server`                                       | 两端 CLI 参数解析                                                                                                         | 静态库；分别只依赖对应 core                                                     |
| `aqua_gui_common`                                                                         | 窗口、主题、外观控件、日志、设置 IO、格式化                                                                               | 静态库；两个桌面 GUI 与测试共用                                                 |
| `aqua_capi`                                                                               | client 侧稳定 C API 共享库 + Android JNI 动态注册                                                                         | 产物 `aqua.dll` / `libaqua.so`；`AQUA_BUILD_C_API=ON` 时定义                    |
| `aqua_server_cli` / `aqua_client_cli`                                                     | 控制台前端                                                                                                                | `AQUA_BUILD_APPS=ON` 时构建                                                     |
| `aqua_client_gui` / `aqua_server_gui`                                                     | 桌面 GUI                                                                                                                  | `AQUA_BUILD_GUI=ON` 且 `aqua_app` 被加入时构建；直链 core 与 `aqua_gui_common`  |
| `aqua_udp_impair`                                                                         | UDP 损伤代理工具                                                                                                          | host-only；`NOT ANDROID` 且 `AQUA_BUILD_APPS` 打开时构建；独立静态库，不链 core |
| 各 `aqua_*_tests` / `aqua_capi_test` / `aqua_cli_contract_tests` / `aqua_udp_impair_test` | GTest 可执行                                                                                                              | 由 `AQUA_BUILD_TEST` 控制；C API 测试另需 `AQUA_BUILD_C_API`                    |

采集与回放分属两个 core target：server 只编译采集，client 只编译回放，平台后端依赖不会传播到另一端。GUI 与 CLI 都直链
core；只有 Android/JNI 使用 `aqua_capi`。测试目标清单见
[testing.md](testing.md)。

### 4.3 CMake 开关

| 选项                                   | 默认 | 作用                                                                                                        |
|----------------------------------------|------|-------------------------------------------------------------------------------------------------------------|
| `AQUA_BUILD_SERVER_CORE`               | ON   | server 侧核心                                                                                               |
| `AQUA_BUILD_CLIENT_CORE`               | ON   | client 侧核心                                                                                               |
| `AQUA_BUILD_TEST`                      | ON   | GTest 目标；server/client 任一关闭时测试跳过并给 warning                                                    |
| `AQUA_BUILD_APPS`                      | ON   | 是否把 `aqua_app` 加入构建（CLI、GUI 与 host 工具都在这个子目录里）；当前需同时开启 server/client 两端 core |
| `AQUA_BUILD_GUI`                       | ON   | 桌面 GUI target；需 manifest feature `gui`                                                                  |
| `AQUA_BUILD_C_API`                     | OFF  | C API / JNI 共享库；依赖 client core；Windows preset 与 Android preset 打开                                 |
| `AQUA_SERVER_RT_DEBUG_LOG`             | OFF  | server 音频 RT 链同步日志；**破坏 RT 契约，仅开发**                                                         |
| `AQUA_CLIENT_RT_DEBUG_LOG`             | OFF  | client 音频 RT 链同步日志；**破坏 RT 契约，仅开发**                                                         |
| `AQUA_CLIENT_PLAYOUT_TARGET_DEBUG_LOG` | OFF  | 决策层日志；不在音频 RT 线程，但每包路径带锁格式化                                                          |

组合约束在 configure 期强制：`AQUA_BUILD_C_API=ON` 需要 `AQUA_BUILD_CLIENT_CORE=ON`；
`AQUA_BUILD_APPS=ON` 当前需要两端 core 同时开启，因为 `aqua_app` 无条件创建两个 CLI 目标，开启测试时测试也链接两端 core。根
`CMakeLists.txt` 对不满足的组合直接报 `FATAL_ERROR`；默认选项与 Android preset 均满足上述约束。

平台后端按条件编入。Windows 使用 WASAPI，Linux 使用 PipeWire，Android 使用 AAudio 播放。
macOS 暂无后端，设备列表为空，无法建立音频会话。

### 4.4 产物落在哪里

- **静态 core 库**：留在各自 build 目录，不发布。
- **`aqua_capi`**：Windows Debug/Release preset 都输出到
  `cmake_build/<preset>/bin/aqua.dll`（C API 测试 exe 也在同一目录）；Android/Ninja 单配置生成器输出到
  `cmake_build/<preset>/bin/libaqua.so`。
- **CLI / GUI 与测试 exe**：Windows / Linux 的 Debug/Release preset 都分别把运行时产物统一输出到
  `cmake_build/<preset>/bin/`，不会再追加 `Debug` / `Release` 子目录。 `.obj`、静态库等中间产物仍留在原构建目录结构中。
- **测试可执行**：Windows / Linux preset 与产品 exe 一样统一输出到对应构建树的 `bin/`；
  未设置运行时输出目录的其他构建仍由生成器决定位置。测试不进入发布包。
- **Android native**：`cmake_build/android-arm64-{debug,release}/bin/libaqua.so`，脚本随后拷到
  `app/src/{debug,release}/jniLibs/arm64-v8a/`；`libc++_shared.so` 放在
  `app/src/main/jniLibs/arm64-v8a/`。
- **APK**：`aqua_app/aqua_android/app/build/outputs/apk/{debug,release}/app-*.apk`。
- **CI 运行时 artifact**：Linux 的四个程序，Windows 的四个 exe + 运行时 DLL（Debug 另附指定 PDB），保留 7 天； Android 的 debug APK 与 release
  APK（CI checkout 没有签名材料，release 产物是 debug-signed）。
- **Release 附件**：Windows 包 `aqua-<version>-windows-x64.zip`，Linux 包 `aqua-<version>-linux-x64.tar.gz`，
  Android 正式包 `aqua-<version>-android-arm64.apk`。Linux 包含四个程序、许可证和 ABI 信息，构建与兼容性见
  [linux.md](linux.md)。各平台提供独立的 `SHA256SUMS-*` 校验文件。
- **受限 Android 调试产物**：R8 mapping 位于
  `aqua_app/aqua_android/app/build/outputs/mapping/release/mapping.txt`；未 strip 的 native 符号位于
  `cmake_build/android-arm64-release/bin/libaqua.so`。Release workflow 将两者作为独立 debug-symbols Actions artifact
  上传（保留 7 天），任一缺失即失败；它们不进入公开 Release。

`cmake_build/`、根目录 `/release/`、`.workbuddy/`、`temp/`、Android 的 `keystore.properties` /
`*.keystore` / `*.jks` 都在 `.gitignore` 中，不得提交；`build/`、`out/`、`cmake-build-*/`
等普通构建目录规则保持不变。`compile_commands.json` 由 preset 生成，用于工具链分析，不是构建输入。

## 5. 版本来源

单一版本源是根 `CMakeLists.txt`：

```cmake
set(AQUA_VERSION "0.5.0")
```

由它派生出：

```text
AQUA_CORE_VERSION
AQUA_SERVER_CLI_VERSION
AQUA_CLIENT_CLI_VERSION
```

CMake 生成两个版本头：`<build>/include/aqua/version.h`（`AQUA_CORE_VERSION`，C API
`aqua_version()` 的返回值）与 `<build>/aqua_app/cli/cli_version.h`（两个 CLI 版本 +
`AQUA_GIT_HASH`）。`--version` 输出 `aqua_server|aqua_client <版本> (<git 短哈希>)`。

需要手动同步的落点只有两个：

| 落点                | 内容                                                       |
|---------------------|------------------------------------------------------------|
| 根 `CMakeLists.txt` | `set(AQUA_VERSION "<x.y.z>")`                              |
| `vcpkg.json`        | 顶层 `"version": "<x.y.z>"`；纯字面量，无法引用 CMake 变量 |

Android **不消费 CMake 变量**：`app/build.gradle.kts` 直接读取根 `CMakeLists.txt` 里的
`AQUA_VERSION` 字面量，按同一规则算 `versionName` 与
`versionCode = major × 1_000_000 + minor × 1_000 + patch`。因此 Gradle 侧也没有第二个版本源。正则只接受纯 `x.y.z`
；带预发布后缀的字符串会让 Gradle 解析失败，不会被静默截断。

`AQUA_GIT_HASH` 在 **configure 时**探测：`git rev-parse --short HEAD`；工作区有 **已跟踪文件**
改动时追加 `-dirty`（`--untracked-files=no`，所以 `temp/`、`.workbuddy/` 等未跟踪目录不会触发）。改代码后不重新 configure，
`--version` 里的哈希可能仍是旧值；需要准确哈希时重跑
`cmake --preset`。

### 5.1 当前版本与 tag 的关系

- 代码版本是 **0.5.0**，没有任何代码路径把预发布后缀写进版本头、二进制、 Android `versionName` 或 C API 返回值。
- 仓库里的预发布 tag 是 `0.5.0-alpha1` … `0.5.0-alpha6`：alpha1/alpha3/alpha4 是附注 tag，alpha2 是轻量 tag，分别指向 0.5.0
  迭代的里程碑提交（alpha4 指向 P6a 之前的 1021 用例提交）。`0.5.0-alpha5` 指向毫秒口径收口与审计修复后的提交（1073/1073）。
  `0.5.0-alpha6` 是轻量 tag `d42baca`（2026-11-24），提交说明为
  `fix(playout): conceal sub-slot holes from pre-hole PCM`；Debug 与 Release 各 1091/1091（serial 与 `-j6` 并行）。它们都
  **不参与构建**，也不改变任何产物版本；不要从 tag 名推断代码里存在 alpha 版本字段——不存在。
- 正式发布只走 `v<x.y.z>`（§8）；预发布 tag 不带 `v` 前缀，不会命中 release workflow。版本字段和 tag 的发布约束见 §8。

## 6. Android 构建

Android 分两层，避免把 native 交叉编译失败与 Gradle/JNI 问题混在同一次调试循环里： **先让 `libaqua.so` 独立构建成功，再进入
Gradle 打包。**

### 6.1 native 库

前置：`ANDROID_NDK_HOME` 已设置、`VCPKG_ROOT` 可用、`cmake` / `ninja` 在 PATH 中；在仓库根执行：

```powershell
# Windows
powershell -ExecutionPolicy Bypass -File aqua_app/aqua_android/build_android.ps1
```

```sh
# Linux（macOS 使用同一脚本，按 NDK prebuilt 目录自动选择 host）
bash aqua_app/aqua_android/build_android.sh
```

参数：

```text
Windows: -SkipDebug / -SkipRelease / -CleanVcpkg
Linux:   --skip-debug / --skip-release / --clean-vcpkg
```

脚本流程：

```text
cmake --preset android-arm64-{debug,release}
cmake --build <build-dir> --target aqua_capi
使用 $ANDROID_NDK_HOME/toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-strip --strip-debug
拷贝 libaqua.so -> app/src/<debug|release>/jniLibs/arm64-v8a/
拷贝 NDK sysroot 的 libc++_shared.so -> app/src/main/jniLibs/arm64-v8a/ 并 strip
```

Android preset 的关键值：`arm64-v8a`、`android-28`、`c++_shared`、Ninja、
`arm64-android` triplet、`AQUA_BUILD_TEST=OFF`、`AQUA_BUILD_APPS=OFF`、
`AQUA_BUILD_SERVER_CORE=OFF`、`AQUA_BUILD_C_API=ON`、`VCPKG_MANIFEST_FEATURES=""`。ABI 只有 arm64-v8a；minSdk 由 app 的
`build.gradle.kts` 固定为 28，compileSdk 为 API 37.2（`compileSdk { version = release(37) { minorApiLevel = 2 } }`），
`buildToolsVersion = "37.0.0"`，targetSdk 为 37。

脚本的 strip 路径按宿主 NDK prebuilt 目录解析：PowerShell 脚本使用 `windows-x86_64`，shell 脚本自动探测
`linux-x86_64` / `darwin-x86_64` / `darwin-arm64`（可用 `ANDROID_NDK_HOST_TAG` 覆盖）。两个脚本都会先校验 NDK 工具链与
vcpkg 路径，再 configure/build `aqua_capi`。

`-SkipDebug` / `-SkipRelease` 只影响本次是否重写对应 jniLibs， **不会删除旧 `.so`**。改过 JNI 接口后如果只重建一个
flavor，另一个 flavor 会带着旧符号打包，真机第一次调用新方法就是
`UnsatisfiedLinkError`（进程崩溃，不是可捕获错误）。因此动 JNI 后两个 flavor 都要重建。

### 6.2 APK（Gradle）

```powershell
cd aqua_app/aqua_android
.\gradlew.bat assembleDebug
.\gradlew.bat assembleRelease
```

```sh
# Linux/macOS（需 JAVA_HOME/JDK 与 Android SDK；ANDROID_HOME 或 local.properties）
cd aqua_app/aqua_android
./gradlew testDebugUnitTest assembleDebug
./gradlew assembleRelease
```

- `jniLibs` 由 AGP 按 buildType 合并 sourceSet：debug/release 各取自己的 `libaqua.so`，
  `libc++_shared.so` 放 `main` 共享。
- 本地 release 从 `aqua_app/aqua_android/keystore.properties` 读取签名材料（该文件与 keystore 均不入 git）；文件缺失时明确回退
  **debug 签名**，只适合内测，不是正式发布资产。
- release 开启 R8（`isMinifyEnabled` + `isShrinkResources`），`proguard-rules.pro` 保留
  `AquaNative` 全名查找；JNI 动态注册依赖该 keep 规则。
- `versionName` / `versionCode` 由根 `CMakeLists.txt` 的版本字面量派生（见 §5）。
- 修改 C++ 后必须重跑 `build_android.ps1` / `build_android.sh` 再打包；Gradle 不会自动重建 native 库。
- 安装/验证：

  ```powershell
  adb devices
  adb -s <device> install -r app\build\outputs\apk\release\app-release.apk
  ```

- 真机回归至少覆盖：连接/断开、设备切换、后台前台服务、音频焦点、logcat（tag `aqua`）。 R8 的 `VerifyError`
  只在相关类首次加载时暴露，能启动到主页不代表 native/JNI 没问题。

### 6.3 Android 与测试的边界

Android preset 关闭测试与 apps，且没有 ctest test preset；Android 上不运行本仓库的 GTest。 C API 的版本/枚举/生命周期/配置装配/5
组快照契约由 host 上的 `aqua_capi_test` 覆盖（Windows 两个配置都开 `AQUA_BUILD_C_API`）；JNI 数值负载的装配与 Android 共用
`aqua_capi_jni_config.h`，由同一测试覆盖。JNI 各分组的写入条数只有 Android 编译期
`static_assert` 锁定，host 测试不执行 JNI 函数体。Android 的真实设备/路由行为只能靠
真机手动验证，自动化覆盖情况见 [testing.md](testing.md)。

## 7. CI 与 Release workflow

### 7.1 CI（`.github/workflows/ci.yml`）

- 触发方式：push/PR 到 `master` 自动运行全部 job；也可手动
  `workflow_dispatch`（忽略 `doc/**`、`README*` 的变更），输入 `target` 为
  `windows` / `linux` / `android` / `sanitize` / `tsan` / `all`。
- Windows job（`windows-2025-vs2026`）：Debug 与 Release 各 configure → build → `ctest`； vcpkg host 依赖只装一次，第二个配置复用缓存。产物是运行时
  artifact（默认保留 7 天），不是 GitHub Release。
- Android job：构建两种配置的 native 库（`build_android.ps1 -CleanVcpkg`），再
  `assembleDebug` / `assembleRelease`；CI checkout 没有 keystore，release APK 是 debug-signed。产物为两个 APK artifact（7
  天）。
- Linux job 在 Ubuntu 24.04 构建 Debug 和 Release、分别运行 `ctest --preset linux-x64-{debug,release}` 并上传产品二进制；
  CI 环境通常没有 PipeWire 会话，`aqua_pipewire_tests` 中的真实会话用例会 SKIP。Android job 不跑 ctest。
- Linux sanitize job 用 `-fsanitize=address,undefined` 构建 Debug 并运行全量 `ctest`；当前关闭 LeakSanitizer
  （第三方/平台退出期资源噪声），聚焦 UAF/OOB/UB。
- Linux TSan job 用 `-fsanitize=thread` 只构建并运行并发重点目标（net/control、runtime、capture/playback manager、
  playout 并发子集）；当前只在 `master` push 或手动 `tsan`/`all` 时运行，PR 暂不强制。
- Windows preset 为运行时产物设置配置专用目录，CI 与本地都输出到对应构建树的 `bin/`；CI 另用
  `-DVCPKG_APPLOCAL_DEPS=ON` 将运行时依赖 DLL 放在 exe 旁边。
- CI 的 `cmake --build --preset ... --parallel` 与 `ctest --preset ...` 和本地 preset 命令一致；差异只在生成器版本、缓存与输出目录覆盖。

### 7.2 Release（`.github/workflows/release.yml`）

- 触发：push 形如 `v*` 的 tag，或手动 dispatch 一个 **已存在**的 tag。手动 dispatch
  还支持 `dry_run=true`：不要求 `tag`，跳过 tag 校验与 `publish` job，仅执行三平台构建、测试、打包并上传
  Actions artifact；无需创建临时 tag 也能验证整条打包链。
- 版本校验：从 `CMakeLists.txt` 正则读 `AQUA_VERSION`，同时读取并校验 `vcpkg.json`
  的 `version`；要求二者都是纯 `x.y.z` 且相等；非 dry-run 时还要求
  `RELEASE_TAG == v$AQUA_VERSION == v$vcpkg.version`。不一致直接失败，避免发布目录名与二进制版本对不上。
  dry-run 仍保留正式 Android 签名 secret 要求，不会退回 debug 签名。
- Windows job：Release configure/build/test；在打包目录内对两个 CLI 冒烟执行
  `--version` / `--help` / `--list-devices`，再生成
  `aqua-<version>-windows-x64.zip`（四个 exe、运行时 DLL、LICENSE 与两份 README）。
- Android job：正式发版要求 `ANDROID_KEYSTORE_BASE64`、`ANDROID_KEYSTORE_PASSWORD`、
  `ANDROID_KEY_ALIAS`、`ANDROID_KEY_PASSWORD`、`ANDROID_CERT_SHA256` 全部存在；先还原
  `release.keystore` 与 `keystore.properties`，再构建 release native 库并 `assembleRelease`。缺失任一 secret 直接失败，不回退
  debug 签名，也不发布 `-debug-signed` 资产。
  `ANDROID_CERT_SHA256` 必须是签名证书 SHA-256 的 **64 位十六进制字符**（不带冒号或空白）；格式错误直接失败。构建后由
  Android SDK build-tools 的 `apksigner verify --print-certs`
  校验证书，缺失证书摘要或与 secret 不匹配也直接失败；公开产物为
  `aqua-<version>-android-arm64.apk`。
- Linux job 在 Ubuntu 24.04 构建 x64 包，检查 CLI 版本和动态库依赖。该发布任务尚待云端运行验证。
- 各平台在各自 artifact 中生成 `SHA256SUMS-*` 校验文件，内容使用 `sha256  文件名` 格式。
- R8 `mapping.txt` 与未 strip `libaqua.so` 仅上传到受限 debug-symbols Actions artifact，路径见 §4.4；找不到即失败，不进入公开
  Release。
- `publish` job 只显式下载三个平台的公开 artifact（不会下载 debug-symbols），使用当前
  `actions/attest-build-provenance` 对 ZIP、tar.gz、APK 与各平台校验文件生成 build provenance attestation，再创建 GitHub Release
  并自动生成 release notes。
- **checkout 的是 `github.sha`，不是 tag 对象**：tag push 时它就是 tag 指向的 commit；手动 dispatch 时它是所选分支/提交的
  HEAD。三个构建 job 都会先解析 tag 指向的 commit，并验证 checked-out HEAD 与它精确一致；手动重跑发版必须选择对应 tag
  的提交作为 workflow ref。

CI 注释里仍有 gRPC/protobuf 时代的文字（例如 Android host 依赖的说明），那是历史注释；
`vcpkg.json` 与 CMake 的依赖闭包里没有 gRPC/protobuf，构建行为以清单和 target 为准。

## 8. 发布与打 tag 流程

发布前检查（全部通过才允许发版）：

1. 版本号已更新：根 `CMakeLists.txt` 的 `AQUA_VERSION` 与 `vcpkg.json` 的 `version` 一致，且为纯 `x.y.z`。
2. 干净的提交上做全量构建：Windows Debug 与 Release 都 configure/build 成功，无新增 warning（以团队基线为准）。
3. 两个 Windows 配置的全量 ctest 全绿；测试口径与当前基线见 [testing.md](testing.md)。
4. CLI `--help` / `--version` / `--list-devices` 与 [configuration.md](configuration.md)、
   [cli.md](cli.md) 的公开语义一致；Release workflow 会在打包目录内执行这三项冒烟检查。
5. 启动日志确认实际音频格式、F、codec 与预期一致；Release 不开 RT 调试日志，也不把 Debug 的 RT 日志结果当性能基线。
6. 在真实部署地址（含 NAT/端口映射）验证 UDP advertised endpoint；必要配置见
   [network.md](network.md) 与 [operations.md](operations.md)。
7. Android 验证 native ABI、`libc++_shared.so`、正式签名与 release 打包，并在真机上点一次 “连接”；R8 相关问题只在真机加载路径暴露。正式
   Release 的五个签名 secrets 必须齐全，且 `ANDROID_CERT_SHA256` 与当前签名证书一致；workflow 会用 `apksigner` 实际复核。
8. 发布产物目录不提交；`cmake_build/`、根目录 `/release/` 已被 gitignore。

打 tag 与发版：

```powershell
git tag -a v0.5.0 -m "Aqua 0.5.0"
git push origin v0.5.0
```

`v0.5.0` 是示例形式：release workflow 要求 tag 为 `v` + 纯 `x.y.z`，且与
`AQUA_VERSION`、`vcpkg.json.version` 完全一致。push 后 workflow 验证 HEAD/tag commit，构建 Windows Release 包与正式签名的
Android release APK，然后创建 GitHub Release。

**关于预发布 tag（`0.5.0-alpha1` … `0.5.0-alpha6`）：**

- 它们是 **纯 tag / 内部里程碑，不是发布版本号**。alpha1/alpha3/alpha4 是附注 tag， alpha2 是轻量 tag；alpha4 指向 P6a 之前的
  1021/1021 提交，alpha5 指向毫秒口径收口与审计修复提交（1073/1073）。alpha6 是轻量 tag `d42baca`
  （2026-11-24），提交说明为 `fix(playout): conceal sub-slot holes from pre-hole PCM`； Debug 与 Release 各 1091/1091（serial
  与 `-j6` 并行）。
- 它们都不带 `v` 前缀，`release.yml` 的 `tags: ["v*"]` 不会命中；即使手动 dispatch 这些 tag，版本校验要求
  `RELEASE_TAG == v0.5.0`，也会拒绝。
- 代码版本仍是 0.5.0；CMake 版本头、CLI `--version`、C API `aqua_version()`、Android
  `versionName` 与所有二进制里都没有 `alpha` 字段。
- **正式发布只支持 `v<x.y.z>`**：tag 过滤与版本校验都不接受预发布后缀；预发布 tag 不触发 CI/Release。要自动发布 alpha/beta
  需要同时改版本产生方式和 workflow，属于独立变更；本文不猜测其行为。

## 9. 常见构建问题

| 现象                                          | 首查                                                                        | 处理                                                              |
|-----------------------------------------------|-----------------------------------------------------------------------------|-------------------------------------------------------------------|
| `permission denied` / 链接报文件占用          | 是否有 IDE、测试进程或 Aqua exe 还在运行                                    | 停掉占用进程后重新 configure/build；不要删除 build 目录一半再续建 |
| CMake 找不到 vcpkg                            | `$env:VCPKG_ROOT`；`<vcpkg-root>/scripts/buildsystems/vcpkg.cmake` 是否存在 | 设置正确的 `VCPKG_ROOT`，必要时 bootstrap vcpkg 后重新 configure  |
| Android：`ANDROID_NDK_HOME is not set`        | 调用方 shell 的变量；CI/自动化子进程是否传播                                | 在调用方显式设置后再运行对应构建脚本                              |
| Android：装机后 JNI 签名不匹配/闪退           | 是否改过 C++/JNI 却只重跑了 Gradle                                          | 重跑对应构建脚本再打包；JNI 变更要两个 flavor 都重建              |
| Android：`INSTALL_FAILED_UPDATE_INCOMPATIBLE` | 设备上的包与当前 APK 签名是否一致（debug ↔ release）                        | 卸载旧包再安装；切换签名会清掉应用数据                            |
| Android：release 打包缺库/R8 报错             | `libaqua.so` 是否在对应 jniLibs；`proguard-rules.pro` 是否保留 JNI 类       | 重跑 native 构建，检查 buildType 合并结果与 keep 规则             |
| Release DLL 缺失                              | 是否启用了 `VCPKG_APPLOCAL_DEPS=ON`（CI/Release 默认）                      | 在 exe 同目录补齐 app-local DLL，或按 CI 的 configure 参数重建    |

## 10. 已知构建/发布约束

1. **generator 字符串与 VS 大版本绑定。** preset 写死 `Visual Studio 18 2026`；换到其他大版本必须同步改
   `CMakePresets.json`，否则 configure 直接找不到生成器。
2. **CMake 下限是 4.2。** CI 钉 4.4.5 是为了稳定 vcpkg ABI 哈希；本地低于 4.2 不能配置。
3. **vcpkg baseline / VS 更新会让二进制缓存整体失效。** 依赖 ABI 由编译器哈希参与，换 VS 或换 baseline
   都应按全量重建处理；不要在两轮里分别改这两件事，也不要只重建一个配置。
4. **Debug 的三个日志宏会破坏 RT 契约或增加每包开销。** 它们只能在 Debug preset 中用于短时复现；Release preset 全部关闭。不要用
   Debug 的 RT 日志跑性能基线。
5. **macOS 只是构建骨架。** 没有采集/播放后端，CLI/GUI 可构建但设备为空。Linux 使用 PipeWire，见 [linux.md](linux.md)。
6. **Android 构建脚本是 Windows 宿主脚本。** NDK strip 路径按 `windows-x86_64` 定位；
   `ANDROID_NDK_HOME` 未传播到子进程时会直接失败。`-Skip*` 不会清理旧 jniLibs，JNI 变更后必须两个 flavor 都重建。
7. **本地 release APK 可能明确使用 debug 签名。** 没有 `keystore.properties`/keystore 时本地构建仍成功，但产物只适合内测；普通
   CI artifact 同样可能是 debug-signed。正式 Release workflow 要求五个签名 secrets 齐全，并强制 `apksigner` 校验证书
   SHA-256；缺失、格式错误或证书不匹配即失败，不发布 debug 签名回退资产。
8. **Android 没有自动化测试入口。** preset 关闭 tests，也没有 test preset；host 的 C API 测试不执行 Android 运行时/JNI。不要把“APK
   构建成功”当成“Android 行为已测试”。
9. **CI 覆盖不是全平台。** Linux 构建并运行 host ctest（真实 PipeWire 会话用例在无会话时 SKIP），macOS 配置、
   Android 运行时测试和 GUI 交互尚无 CI 覆盖。
10. **重复的旧说明可能滞后。** 根 README 的版本徽章等展示值不在构建链里，可能落后于
    `CMakeLists.txt`；版本以代码与 §5.1 的 tag 口径为准，不以文案/徽章为准。

## 11. 关联文档

- 系统边界、线程与启动/停止顺序：[architecture.md](architecture.md)
- 服务端采集、编码、pacing 与队列：[server_audio_path.md](server_audio_path.md)
- 客户端播放窗口、目标水位与掩盖：[client_playback.md](client_playback.md)
- 控制面、UDP wire、地址族与部署边界：[network.md](network.md)
- 诊断字段与日志点位：[diagnostics.md](diagnostics.md)
- 全部默认值、范围与 CLI 参数：[configuration.md](configuration.md)
- 测试矩阵与失败复现：[testing.md](testing.md)
- 排障与部署限制：[operations.md](operations.md)
- 当前残余与重开条件：[known_issues.md](known_issues.md)
