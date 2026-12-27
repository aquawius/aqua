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
(loopback) or a microphone — and sends it over UDP to one or more **Clients** on the same local network, which play it
back in real time. Control runs over a small custom binary TCP protocol; audio runs over RTP-style UDP datagrams. PCM
is passed through without implicit transcoding, and Opus can be negotiated per session/stream.

## Screenshots

**Server (Windows)** — service parameters, runtime diagnostics and the live session list:

![Aqua Server GUI](assets/screenshot-server.jpg)

**Client (Windows)** — connection, stream requests, and the live latency/status telemetry:

![Aqua Client GUI](assets/screenshot-client.jpg)

**Android receiver** — the same stream requests and diagnostics on a phone:

<p align="center"><img src="assets/screenshot-android.jpg" alt="Aqua Android receiver app" width="320"></p>

## Features

- **Real-time LAN streaming** — capture the system output mix (loopback) or a microphone on one machine and play it on
  one or more clients on the same network.
- **Low-latency playout** — a fixed-capacity packet store, target water level, time-domain concealment, re-anchor and
  rate control keep output continuous through jitter and loss.
- **PCM passthrough + Opus** — PCM is streamed without implicit transcoding; Opus can be negotiated per stream
  (codec / packet duration / bitrate).
- **Desktop GUI and CLI** — Windows server and client GUIs (Dear ImGui + SDL3) with live telemetry: latency trend
  chart, jitter, gap rate, reorder/late, underruns, concealment and playback state. Full-featured CLIs speak the same
  protocol.
- **Android receiver** — arm64-v8a playback app (AAudio) with the same stream requests and diagnostics surface.
- **Honest device semantics** — a pinned capture device is strict: the server stops if it disappears instead of
  silently switching sources. A pinned playback device falls back to the system default.
- **Lab tooling** — the `udp_impair` impairment proxy (delay, loss, reorder, bandwidth caps) exercises the stack under
  adverse network conditions.

## Platform support

| Platform | Capture                 | Playback | Current status                                                    |
|----------|-------------------------|----------|-------------------------------------------------------------------|
| Windows  | WASAPI input / loopback | WASAPI   | CLI server/client and desktop GUI; usable                         |
| Android  | —                       | AAudio   | Receiver app (arm64-v8a, Android 9+); **capture not implemented** |
| Linux    | PipeWire input / loopback | PipeWire | CLI server/client and desktop GUI; x64 presets                    |
| macOS    | —                       | —        | Build skeleton only; no audio backend                             |

Android is playback-only: it cannot act as a Server and cannot capture audio. Linux requires a running PipeWire
session. macOS has no audio backend yet. See [Linux setup](doc/linux.md). For product status and open work,
see [doc/status.md](doc/status.md).

## Quick start

### Download

Prebuilt binaries are published on the [Releases page](https://github.com/aquawius/aqua/releases):

| Asset                              | Contents                                                                                                                  |
|------------------------------------|---------------------------------------------------------------------------------------------------------------------------|
| `aqua-<version>-windows-x64.zip`   | Windows server & client: `aqua_server_cli.exe`, `aqua_client_cli.exe`, `aqua_server_gui.exe`, `aqua_client_gui.exe` + runtime DLLs |
| `aqua-<version>-android-arm64.apk` | Android receiver app (arm64-v8a, Android 9+)                                                                              |

SHA-256 checksums (`SHA256SUMS-*`) are published alongside each package.

### Stream in three steps

1. **Sender PC** — run `aqua_server_gui.exe`. It captures the default output device's mix by default; start the
   service from the service panel.
2. **Receiver PC** — run `aqua_client_gui.exe`, enter the server's LAN address, choose a playback device and connect.
   From a terminal: `aqua_client_cli.exe --server-ip <server-lan-ip>`.
3. **Android** — install the APK, enter the server IP and control port (default `50051`) and connect.

Control (TCP) and data (UDP) both default to port **50051**. Make sure the firewall allows both between the machines.

### CLI

```powershell
.\aqua_server_cli.exe
.\aqua_client_cli.exe --server-ip <server-lan-ip>
```

Common variations:

```powershell
.\aqua_server_cli.exe --capture-source input          # capture a microphone instead of the system mix
.\aqua_server_cli.exe --capture-device "{...}"
.\aqua_client_cli.exe --server-ip <server-lan-ip> --output-device "{...}"
```

A pinned capture device is strict: if it disappears, the Server stops instead of silently switching sources. A pinned
playback device falls back to the system default if it disappears. `--help` lists every option; `--list-devices`
enumerates the audio devices visible to each program.

## Build from source

### Prerequisites

- CMake ≥ 4.2 and vcpkg in manifest mode (`VCPKG_ROOT`)
- Windows: Visual Studio 2026
- Android (optional): Android NDK (`ANDROID_NDK_HOME`), JDK / Android SDK

### Windows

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

Build outputs are under `cmake_build/`:

```powershell
.\cmake_build\windows-x64-debug\bin\aqua_server_cli.exe
.\cmake_build\windows-x64-debug\bin\aqua_client_cli.exe --server-ip <server-lan-ip>
```

### Desktop GUI

`aqua_client_gui` / `aqua_server_gui` (Dear ImGui + SDL3) are built by the same desktop presets. The client provides
connection, playback-device selection, stream requests (codec / packet duration / Opus bitrate), nine millisecond
playout parameters, device/endpoint tuning, diagnostics and a live log. The server provides service parameters (ports /
binds / capture device / default codec / millisecond packet durations / session), the session list and full
diagnostics. Linux uses PipeWire. macOS builds the GUI but cannot start an audio session yet.

### Android app

```powershell
# 1. Cross-compile libaqua.so and sync it into the per-buildType jniLibs
powershell -ExecutionPolicy Bypass -File aqua_app/aqua_android/build_android.ps1

# 2. Package the APK
cd aqua_app/aqua_android
.\gradlew.bat assembleDebug    # or assembleRelease
```

```sh
# Linux/macOS equivalent (JDK + Android SDK/NDK + vcpkg required)
bash aqua_app/aqua_android/build_android.sh
cd aqua_app/aqua_android
./gradlew testDebugUnitTest assembleDebug    # or assembleRelease
```

The APK lands in `aqua_app/aqua_android/app/build/outputs/apk/`. Local release signing is read from
`keystore.properties` (not committed); without it, a local `assembleRelease` is explicitly debug-signed and is not a
formal release asset. The tag-triggered Release workflow requires all Android signing secrets and does not publish a
debug-signed fallback. See
[doc/android.md](doc/android.md) for the current Android feature set, build details and gaps.

## Development

### Project layout

```
aqua_core/              # streaming core: protocol, session, capture/playback backends, diagnostics
aqua_app/
  cli/                  # aqua_server_cli / aqua_client_cli
  gui/                  # aqua_server_gui / aqua_client_gui (Dear ImGui + SDL3)
  aqua_android/         # Android receiver app (JNI + AAudio)
  tools/udp_impair/     # network impairment proxy for lab testing
doc/                    # maintained documentation — start at doc/README.md
assets/                 # screenshots used by the READMEs
```

### Tests

The latest measured baseline is **1321 cases green in Debug** (0 disabled, measured 2026-12-13).
Release was last measured at 1303 and has not been re-run since, so its number is stale:

```powershell
ctest --preset windows-x64-debug
ctest --preset windows-x64-release
```

Coverage includes the core protocol and playout state machines, deterministic simulation harnesses, C API/JNI
contracts, GUI building blocks and CLI contracts. [doc/testing.md](doc/testing.md) explains the test layering and how
to drive the impairment proxy.

### CI and releases

CI runs automatically on pushes and pull requests to `master`, and can also be triggered manually
(`workflow_dispatch`; pick `windows`, `linux`, `android`, `sanitize` or `all`). The Linux job builds Debug and
Release, runs `ctest` for both configurations, and uploads product binaries; a Linux ASan+UBSan job runs the Debug
suite under sanitizers. The Windows job builds Debug and
Release and runs the full `ctest` suite; the Android job builds both native flavours and the two APKs (debug-signed,
because the checkout carries no keystore). Tags trigger the Release workflow, which
publishes the Windows zip, Linux x64 tarball and Android APK with SHA-256 checksums. The Linux package is built on
Ubuntu 24.04. Android release signing requires
repository secrets; a debug-signed fallback is never published.

## Documentation

The maintained documentation lives in [doc/README.md](doc/README.md). Start there for the full index and reading paths.

| Document                                                       | Purpose                                                                           |
|----------------------------------------------------------------|-----------------------------------------------------------------------------------|
| [doc/README.md](doc/README.md)                                 | Documentation index, rules and source map                                         |
| [doc/architecture.md](doc/architecture.md)                     | System structure, threads, lifecycle and invariants                               |
| [doc/cli.md](doc/cli.md)                                       | CLI parser contract, main loops, flags and exit codes                             |
| [doc/configuration.md](doc/configuration.md)                   | Authoritative defaults, limits and CLI/C API values                               |
| [doc/status.md](doc/status.md)                                 | Current product status and accepted residuals                                     |
| [doc/android.md](doc/android.md)                               | Android status, AAudio backend and C API/JNI boundary                             |
| [doc/build_and_release.md](doc/build_and_release.md)           | Presets, dependencies, Android packaging and release                              |
| [doc/testing.md](doc/testing.md)                               | Test layering, contract tests, simulation harness and impairment-proxy usage      |
| [doc/server_audio_path.md](doc/server_audio_path.md)           | Capture → timeline → block ring → per-stream split/encode → pacing/fanout          |
| [doc/client_playback.md](doc/client_playback.md)               | Receive/reassemble → PacketStore → water level/estimates → decode/conceal/device   |
| [doc/playback_tuning.md](doc/playback_tuning.md)               | Tuning order, profile gradients, parameter trade-offs and log reading             |
| [doc/network.md](doc/network.md)                               | Control plane v1, UDP wire/fragmentation/marker, sessions, liveness, security     |
| [doc/devices_and_switching.md](doc/devices_and_switching.md)   | Device model, routing axes, switch transactions, WASAPI/AAudio contracts          |
| [doc/diagnostics.md](doc/diagnostics.md)                       | Snapshot groups/fields, render keys, decision inputs, log points and debug macros  |
| [doc/operations.md](doc/operations.md)                         | Symptom → check → action playbook, latency/jitter attribution, deployment limits  |
| [doc/known_issues.md](doc/known_issues.md)                     | Accepted trade-offs/residuals with status, evidence and reopen conditions         |
| [doc/decisions.md](doc/decisions.md)                           | Frozen decisions and "do not reintroduce" notes (including rejected alternatives) |

When documentation and source disagree, the source code and tests are authoritative.

## License

Distributed under the [MIT License](LICENSE).
