# Tri_Player

A Windows desktop media player with optional OpenXR (SteamVR) headset output,
an embedded web Browser panel, and BLE control of Kiiroo devices (Keon 2,
PowerBlow R1, PowerShot). It plays funscript-scripted video, can derive
PowerShot output from the video itself, and accepts live position input from a
local Buttplug client.

> **Status:** beta. Device support is hardware-tested only for the Keon 2; read
> [`docs/devices/powerblow.md`](docs/devices/powerblow.md) before using
> PowerBlow. Use at your own risk.

See [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) for how it works and
[`docs/devices/`](docs/devices/) for per-device protocol notes.

## Requirements

- Windows 10/11, 64-bit
- A GPU/driver with OpenGL 3 support
- **To build:** Visual Studio 2022 (or Build Tools) with the *Desktop development
  with C++* workload and a Windows 10/11 SDK, [CMake](https://cmake.org/) 3.21 or
  newer, and [Git](https://git-scm.com/) (CMake downloads several dependencies
  with Git at configure time)
- **Optional at runtime:** Google Chrome (for the Browser panel); an OpenXR
  runtime such as SteamVR (for headset output); a Bluetooth LE adapter (for
  devices)

## Building from source

All commands are for PowerShell, run from the repository root. Third-party
code is **not** stored in this repository; you set up two things by hand and
CMake downloads the rest.

### 1. Clone

```powershell
git clone https://github.com/<your-account>/<your-repo>.git
cd <your-repo>
```

### 2. Get Dear ImGui

```powershell
git clone --branch v1.91.9b --depth 1 https://github.com/ocornut/imgui.git third_party/imgui
```

### 3. Get libmpv (video playback)

Without libmpv the app builds but cannot play video. Download the Windows x64
package from
<https://github.com/ben-ic/libmpv-win64/releases/tag/v0.41.0-da4789c-static>
and place two files here:

```text
third_party/mpv/lib/mpv.lib
third_party/mpv/bin/mpv-2.dll
```

Details: [`third_party/mpv/README.md`](third_party/mpv/README.md).

### 4. Configure and build

```powershell
cmake -S . -B build -DTRI_PLAYER_ENABLE_LIBMPV=ON
cmake --build build --config Release --target Tri_Player_Desktop
```

The first configure downloads GLFW, IXWebSocket, nlohmann/json, the OpenXR SDK,
the OpenVR SDK and the mpv headers, so it needs an internet connection and may
take a few minutes. If you installed CMake somewhere that is not on your `PATH`,
call it by full path, for example
`& "C:\Program Files\CMake\bin\cmake.exe" -S . -B build ...`.

### 5. Run

The build output is `build\Release\Tri_Player_Desktop.exe`. The build also puts
`mpv-2.dll` and `Tri_Player_SteamVR_Keyboard.exe` in that folder. Run it from
there or from the repository root:

```powershell
.\build\Release\Tri_Player_Desktop.exe
```

The app finds its icons in `src/ui/res` relative to the working directory or the
executable (`build\Release\` works as-is). Diagnostic logging is off by default;
turn it on in *Video Settings* to write `tri_player.log`.

### Build options

| Option | Default | Purpose |
| --- | --- | --- |
| `TRI_PLAYER_ENABLE_LIBMPV` | `OFF` | Enable video playback through libmpv (set `ON`) |
| `MPV_ROOT` | `third_party/mpv` | Where `mpv.lib` / `mpv-2.dll` live |
| `KEON_DEVICE_NAME` | `KEON2` | Bluetooth name your Keon 2 advertises. Stock units use `KEON2`; if yours was renamed, configure with e.g. `-DKEON_DEVICE_NAME=ZONE` |

Other targets: `Tri_Player` (legacy Win32 device test harness) and `ble_probe`
(BLE explorer). Build them with `--target Tri_Player` / `--target ble_probe`.

## Releases

When Windows builds are published, link them from the repository’s
[Releases](https://github.com/OWNER/REPOSITORY/releases) page (replace the
placeholder with the repository URL). A release zip should contain:

```text
Tri_Player_Desktop.exe
Tri_Player_SteamVR_Keyboard.exe
mpv-2.dll
src/ui/res/            (the PNG/ICO files; keeps the app's icon lookup working)
LICENSE
THIRD_PARTY_NOTICES.md
```

Because binaries are distributed under the GPL, tag the exact commit each
release was built from and link to it in the release notes so recipients can get
the corresponding source.

## License

Copyright (C) 2026 Tri_Player contributors.

Tri_Player application code is licensed under the **GNU General Public License
version 3 only (GPL-3.0-only)**. You may redistribute and modify the covered
code under the terms of that license. The complete license text is in
[`LICENSE`](LICENSE). This project is provided without warranty; see the
license for the full warranty disclaimer and terms.

Third-party components are subject to their own licenses and notices, summarized
in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md). Those component notices
and license texts must be preserved as applicable.

The optional libmpv Windows package is not committed to this repository. Before
redistributing a binary release that includes `mpv-2.dll`, review the package's
licenses and notices, arrange access to the corresponding source and applicable
modifications/build materials as required by the licenses, and include all
required notices. See [`third_party/mpv/README.md`](third_party/mpv/README.md).
