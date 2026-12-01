# Aqua

[English](README.md) | [中文](README_zh.md)

> Stream the sound playing on one device to another device on your LAN — in real time.

![C++23](https://img.shields.io/badge/C%2B%2B-23-blue)
![CMake](https://img.shields.io/badge/CMake-4.2-064F8C)
![version](https://img.shields.io/badge/version-0.5.0-lightgrey)
![License](https://img.shields.io/badge/license-MIT-green)
![Platform](https://img.shields.io/badge/platform-Windows%20%C2%B7%20Android-0078D4)
[![GitHub stars](https://img.shields.io/github/stars/aquawius/aqua?style=social)](https://github.com/aquawius/aqua)

Aqua is a low-latency LAN audio streaming system. A **Server** captures one audio source — the system output mix
(loopback) or a microphone — and sends it over UDP to one or more **Clients**
on the same local network, which play it back in real time. Control runs over a small custom binary TCP protocol; audio
runs over RTP-style UDP datagrams. PCM is passed through without implicit transcoding, and Opus can be negotiated per
session/stream.

## Platform support

| Platform | Capture                 | Playback | Current status                                                    |
|----------|-------------------------|----------|-------------------------------------------------------------------|
| Windows  | WASAPI input / loopback | WASAPI   | CLI server/client and desktop GUI; usable                         |
| Android  | —                       | AAudio   | Receiver app (arm64-v8a, Android 9+); **capture not implemented** |
| Linux    | —                       | —        | Build skeleton only; no audio backend                             |
| macOS    | —                       | —        | Build skeleton only; no audio backend                             |

Android is playback-only: it cannot act as a Server and cannot capture audio. The Linux/macOS presets configure and
build, but audio devices cannot be opened there. For the honest product status, accepted residuals and open work,
see [doc/status.md](doc/status.md).

## Quick start

### Prerequisites

- CMake ≥ 4.2 and vcpkg in manifest mode (`VCPKG_ROOT`)
- Windows: Visual Studio 2026
- Android (optional): Android NDK (`ANDROID_NDK_HOME`), JDK / Android SDK

### Build and test (Windows)

```powershell
cmake --preset windows-x64-debug
cmake --build --preset windows-x64-debug --parallel
ctest --preset windows-x64-debug
```

Release build:

```powershell
cmake --preset windows-x64-release
cmake --build --preset windows-x64-release --parallel
```

Build outputs are under `cmake_build/`. `--help` lists every option; `--list-devices` enumerates the audio devices
visible to each program.

### Run

Start the Server (it captures the default output device's mix by default), then point a Client at the Server's LAN
address:

```powershell
.\cmake_build\windows-x64-debug\aqua_app\Debug\aqua_server_cli.exe
.\cmake_build\windows-x64-debug\aqua_app\Debug\aqua_client_cli.exe --server-ip <server-lan-ip>
```

Common variations:

```powershell
.\cmake_build\windows-x64-debug\aqua_app\Debug\aqua_server_cli.exe --capture-source input          # capture a microphone instead of the system mix
.\cmake_build\windows-x64-debug\aqua_app\Debug\aqua_server_cli.exe --capture-device "{...}"
.\cmake_build\windows-x64-debug\aqua_app\Debug\aqua_client_cli.exe --server-ip <server-lan-ip> --output-device "{...}"
```

A pinned capture device is strict: if it disappears, the Server stops instead of silently switching sources. A pinned
playback device falls back to the system default if it disappears.

### Desktop GUI

`aqua_client_gui` / `aqua_server_gui` (Dear ImGui + SDL3) are built by the same desktop presets. The client provides
connection, playback-device selection, stream requests (codec / packet duration / Opus bitrate), nine millisecond
playout parameters, device/endpoint tuning, diagnostics and a live log. The server provides service parameters (ports /
binds / capture device / default codec / millisecond packet durations / session), the session list and full diagnostics.
They build on Linux/macOS, but without an audio backend they cannot start a session.

### Android app

```powershell
# 1. Cross-compile libaqua.so and sync it into the per-buildType jniLibs
powershell -ExecutionPolicy Bypass -File aqua_app/aqua_android/build_android.ps1

# 2. Package the APK
cd aqua_app/aqua_android
.\gradlew.bat assembleDebug    # or assembleRelease
```

The APK lands in `aqua_app/aqua_android/app/build/outputs/apk/`. Local release signing is read from
`keystore.properties` (not committed); without it, a local `assembleRelease` is explicitly debug-signed and is not a
formal release asset. The tag-triggered Release workflow requires all Android signing secrets and does not publish a
debug-signed fallback. See
[doc/android.md](doc/android.md) for the current Android feature set, build details and gaps.

## Documentation

The maintained documentation lives in [doc/README.md](doc/README.md). Start there for the full index and reading paths.

| Document                                             | Purpose                                               |
|------------------------------------------------------|-------------------------------------------------------|
| [doc/README.md](doc/README.md)                       | Documentation index, rules and source map             |
| [doc/architecture.md](doc/architecture.md)           | System structure, threads, lifecycle and invariants   |
| [doc/cli.md](doc/cli.md)                             | CLI parser contract, main loops, flags and exit codes |
| [doc/configuration.md](doc/configuration.md)         | Authoritative defaults, limits and CLI/C API values   |
| [doc/status.md](doc/status.md)                       | Current product status and accepted residuals         |
| [doc/android.md](doc/android.md)                     | Android status, AAudio backend and C API/JNI boundary |
| [doc/build_and_release.md](doc/build_and_release.md) | Presets, dependencies, Android packaging and release  |

When documentation and source disagree, the source code and tests are authoritative.

## License

Distributed under the [MIT License](LICENSE).
