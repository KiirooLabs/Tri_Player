
[![Watch the Tri_Player Beta Trailer](docs/images/Tri_Player_Trailer.jpg)](https://youtu.be/1x-h-0DUp2Q)

# Tri_Player

A Windows desktop media player with optional OpenXR (SteamVR) headset output, an embedded web Browser panel, and BLE control of Kiiroo devices (Keon 2, PowerBlow R1, PowerShot). It plays funscript-scripted video, can derive PowerShot output from the video itself, and accepts live position input from a local Buttplug client.

> **Status:** Beta. Device support is hardware-tested only for the Keon 2; read [docs/devices/powerblow.md](docs/devices/powerblow.md) before using PowerBlow. Use at your own risk.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for how it works and [docs/devices/](docs/devices/) for per-device protocol notes.

## Requirements

- Windows 10/11, 64-bit.
- A GPU/driver with OpenGL 3 support.
- **To build:** Visual Studio 2022 (or Build Tools) with the *Desktop development with C++* workload and a Windows 10/11 SDK, [CMake](https://cmake.org/) 3.21 or newer, and [Git](https://git-scm.com/).
- **Optional at runtime:** Google Chrome (Browser panel); an OpenXR runtime such as SteamVR (headset output); a Bluetooth LE adapter (device connections).
- **For prebuilt Windows releases:** Microsoft Visual C++ v14 Redistributable (x64), installed separately if it is not already present. [Download the x64 Redistributable](https://aka.ms/vc14/vc_redist.x64.exe).

## Building from source

All commands are for PowerShell, run from the repository root. Third-party code is **not** stored in this repository; you set up two things by hand and CMake downloads the rest.

### 1. Clone

```powershell
git clone https://github.com/KiirooLabs/Tri_Player.git
cd Tri_Player
```

### 2. Get Dear ImGui

```powershell
git clone --branch v1.91.9b --depth 1 https://github.com/ocornut/imgui.git third_party/imgui
```

### 3. Get libmpv (video playback)

Without libmpv the app builds but cannot play video.

Download the Windows x64 static package from:

https://github.com/ben-ic/libmpv-win64/releases/tag/v0.41.0-da4789c-static

Place the two files here:

```text
third_party/mpv/lib/mpv.lib
third_party/mpv/bin/mpv-2.dll
```

The selected package and its bundled dependency/build information are maintained at [ben-ic/libmpv-win64](https://github.com/ben-ic/libmpv-win64).

Details: [third_party/mpv/README.md](third_party/mpv/README.md).

### 4. Configure and build

```powershell
cmake -S . -B build -DTRI_PLAYER_ENABLE_LIBMPV=ON
cmake --build build --config Release --target Tri_Player
```

The first configure downloads GLFW, IXWebSocket, nlohmann/json, the OpenXR SDK, the OpenVR SDK and the mpv headers, so it needs an internet connection and may take a few minutes.

If you installed CMake somewhere that is not on your `PATH`, call it by full path, for example:

```powershell
& "C:\Program Files\CMake\bin\cmake.exe" -S . -B build -DTRI_PLAYER_ENABLE_LIBMPV=ON
```

### 5. Run

The main build output is:

```text
build\Release\Tri_Player.exe
```

The build also places these runtime files in that folder:

```text
build\Release\mpv-2.dll
build\Release\Tri_Player_SteamVR_Keyboard.exe
```

Run the application:

```powershell
.\build\Release\Tri_Player.exe
```

The app finds its icons in `src/ui/res` relative to the working directory or the executable (`build\Release\` works as-is).

Diagnostic logging is off by default; turn it on in *Video Settings* to write `tri_player.log`.

### Build options

| Option | Default | Purpose |
|---|---|---|
| `TRI_PLAYER_ENABLE_LIBMPV` | `OFF` | Enable video playback through libmpv (set `ON`) |
| `MPV_ROOT` | `third_party/mpv` | Where `mpv.lib` / `mpv-2.dll` live |
| `KEON_DEVICE_NAME` | `KEON2` | Keon 2 Bluetooth name configuration |

## Releases

Official Windows builds are published on the [Tri_Player GitHub Releases page](https://github.com/KiirooLabs/Tri_Player/releases).

### Windows x64 beta package

Prebuilt Windows beta releases are distributed as portable ZIP archives. Extract the **entire archive** into a folder before running the application. Do not move the executables or DLLs away from one another.

The Windows x64 package contains:

```text
Tri_Player.exe
Tri_Player_SteamVR_Keyboard.exe
mpv-2.dll
README.md
LICENSE
THIRD_PARTY_NOTICES.md
THIRD_PARTY_LICENSES/
docs/
src/ui/res/
```

- `Tri_Player.exe` is the main application.
- `Tri_Player_SteamVR_Keyboard.exe` is the SteamVR keyboard companion.
- `mpv-2.dll` provides the libmpv video playback backend.
- `src/ui/res/` contains the application's interface graphics and icons. Preserve this directory and its relative path.
- `docs/` contains the architecture and device documentation.
- `THIRD_PARTY_LICENSES/` contains collected third-party license texts.
- `LICENSE` and `THIRD_PARTY_NOTICES.md` provide the project's licensing and attribution information.

The static `.lib` files used during compilation are not runtime dependencies and are not included in the release ZIP.

### Installation

1. Download the Windows x64 beta ZIP from the [Releases page](https://github.com/KiirooLabs/Tri_Player/releases).
2. Extract the complete ZIP into a folder.
3. Install the [Microsoft Visual C++ v14 Redistributable (x64)](https://aka.ms/vc14/vc_redist.x64.exe) if it is not already installed.
4. Run `Tri_Player.exe`.

Keep `mpv-2.dll`, `Tri_Player_SteamVR_Keyboard.exe`, and the `src/ui/res/` directory in their original locations relative to the main executable.

### Release source and licensing

Each release should identify the exact Git commit from which its binaries were built. Release notes should link to the corresponding source revision.

Tri_Player application source is available in this repository under the GPL-3.0-only license. Third-party components retain their own licenses and source-distribution obligations. The project source repository alone does not replace corresponding-source requirements for separately bundled third-party binaries.

See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and `THIRD_PARTY_LICENSES/` for third-party information. Any required corresponding source, build materials, modifications, and additional notices must be made available as required by the applicable licenses before binary distribution.

## License

Copyright (C) 2026 Tri_Player contributors.

Tri_Player application code is licensed under the **GNU General Public License version 3 only (GPL-3.0-only)**. You may redistribute and modify the covered code under the terms of that license. The complete license text is in [LICENSE](LICENSE). This project is provided without warranty; see the license for the full warranty disclaimer and terms.

Third-party components are subject to their own licenses and notices, summarized in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Their applicable license texts and copyright notices must be preserved.

Tri_Player is an independent Windows media player and VR companion for Kiiroo-compatible devices, maintained by KiirooLabs.
This project is separate from the Nintendo Switch homebrew application TriPlayer by tallbl0nde. The two projects are independently developed and are not affiliated with one another.

### libmpv package and bundled dependencies

Tri_Player uses the Windows x64 libmpv package published at [ben-ic/libmpv-win64](https://github.com/ben-ic/libmpv-win64), specifically the `v0.41.0-da4789c-static` release.

The package's release information identifies bundled supporting libraries including FFmpeg, libass, libplacebo, zlib, HarfBuzz, FreeType, and FriBidi. These components retain their individual licenses and applicable source-distribution requirements.

The package repository is the reference for the selected Windows build, its dependency information, and available package materials. Refer to the respective upstream projects for component source code and licensing information. The package repository should not be assumed to contain all corresponding source files or independently satisfy every redistribution requirement.

See [third_party/mpv/README.md](third_party/mpv/README.md) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for further details.
