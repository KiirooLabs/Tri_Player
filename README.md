
[![Watch the Tri_Player Beta Trailer](docs/images/Tri_Player_Trailer.jpg)](https://youtu.be/1x-h-0DUp2Q)

# Tri_Player

A Windows desktop media player with optional OpenXR headset output, an embedded Chrome-based Browser, still-image browsing, and BLE control of Kiiroo devices (Keon 2, PowerBlow R1, PowerShot). It plays funscript-scripted video, can derive PowerShot output from video frames, accepts live position input from a local Buttplug client, and can turn manga pages into an approximate 2.5D VR scene using the optional local Depth Anything V2 Small model. A see-through AR mode uses OpenXR alpha blending and chroma keying on compatible runtimes.

> **Status:** Beta. Device support is hardware-tested only for the Keon 2; read [docs/devices/powerblow.md](docs/devices/powerblow.md) before using PowerBlow. Use at your own risk.

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for how it works and [docs/devices/](docs/devices/) for per-device protocol notes.

## Requirements

- Windows 10/11, 64-bit.
- A GPU/driver with OpenGL 3 support.
- **To build:** Visual Studio 2022 (or Build Tools) with the *Desktop development with C++* workload and a Windows 10/11 SDK, [CMake](https://cmake.org/) 3.21 or newer, and [Git](https://git-scm.com/).
- **Optional at runtime:** Google Chrome (Browser panel); an OpenXR runtime such as SteamVR (headset output); a Bluetooth LE adapter (device connections). The Depth Anything V2 installer needs an internet connection for its first-time runtime/model downloads. See-through AR requires an OpenXR runtime that advertises both opaque and alpha-blend modes; the headset/runtime must provide the environment background.
- **For official Windows installer releases:** Setup checks for the required Microsoft Visual C++ v14 x64 runtime and offers to download and install a supported runtime from Microsoft if it is missing or too old. Source-built executables may require the runtime to be installed separately. [Download the x64 Redistributable](https://aka.ms/vc14/vc_redist.x64.exe).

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

The first configure downloads GLFW, IXWebSocket, nlohmann/json, the OpenXR SDK and the mpv headers, so it needs an internet connection and may take a few minutes.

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
build\Release\resources\ai\depth_anything_v2_install.ps1
build\Release\resources\ai\depth_anything_v2_worker.py
```

The two files under `resources\ai\` are required by the optional Depth Anything V2 installer and inference worker. Keep the complete `resources\ai\` directory beside `Tri_Player.exe`; the model weights and isolated Python environment are downloaded separately when requested.

Run the application:

```powershell
.\build\Release\Tri_Player.exe
```

The app resolves its icons from `src/ui/res` beside the executable first, then checks the working directory for development builds. Keep the `src/ui/res/` folder beside `Tri_Player.exe` in packaged builds.

Diagnostic logging is off by default; turn it on in *Video Settings*. The log is stored at `%LOCALAPPDATA%\Tri_Player\tri_player.log` on Windows.

### Application data

On Windows, writable application data is stored separately from the program files in `%LOCALAPPDATA%\Tri_Player`. It includes the ImGui layout (`imgui.ini`), device settings (`devices.ini`), explorer and Browser bookmarks, diagnostic log, update-check cache, and Keon calibration CSV files. The Chrome profile, optional Depth Anything V2 runtime/model, and temporary Browser manga cache are also stored below this directory. The manga capture cache is cleared during orderly application shutdown. On first startup, legacy files are copied from previous working-directory, executable-directory, or roaming-AppData locations when the destination does not already exist; original files are left in place.

### Application version metadata

CMake embeds the application version and release channel in each executable.
Unconfigured development builds identify themselves as `0.0.0-dev` on the
window title bar and use the `dev` channel. A release build should set all
three values to match its GitHub release:

```powershell
cmake -S . -B build -DTRI_PLAYER_ENABLE_LIBMPV=ON -DTRI_PLAYER_VERSION=1.2.3-beta.1 -DTRI_PLAYER_CHANNEL=beta -DTRI_PLAYER_RELEASE_TAG=v1.2.3-beta.1
```

The example version is illustrative; use the exact version, channel, and tag
assigned to the release being built. The release channel must be `dev`, `beta`,
or `stable`.

### Build options

| Option | Default | Purpose |
|---|---|---|
| `TRI_PLAYER_ENABLE_LIBMPV` | `OFF` | Enable video playback through libmpv (set `ON`) |
| `MPV_ROOT` | `third_party/mpv` | Where `mpv.lib` / `mpv-2.dll` live |
| `KEON_DEVICE_NAME` | `KEON2` | Keon 2 Bluetooth name configuration |

## Releases

Official Windows builds are published on the [Tri_Player GitHub Releases page](https://github.com/KiirooLabs/Tri_Player/releases).

### Installer-ready core package

The installer pipeline uses a version-specific `Tri_Player_Core_Windows_x64.zip` plus a separate `release-manifest.json`. Generate these files from a clean Release build with:

```powershell
cmake -S . -B build -DTRI_PLAYER_ENABLE_LIBMPV=ON -DTRI_PLAYER_VERSION=1.2.3-beta.1 -DTRI_PLAYER_CHANNEL=beta -DTRI_PLAYER_RELEASE_TAG=v1.2.3-beta.1
cmake --build build --config Release --target Tri_Player
.\tools\package-release.ps1
```

Replace the example version, channel, and tag with the exact values for the release. The packaging script requires a clean Git working tree and a release tag pointing to the current commit by default, verifies the x64 executable and the pinned libmpv development/runtime files, creates a deterministic core ZIP, and records its SHA-256, size, source commit, pinned upstream mpv asset information, and the minimum Visual C++ runtime version required by the compiler toolset in the manifest. `-AllowDirtyWorkingTree` bypasses the Git cleanliness and tag checks for local packaging tests; the manifest marks those packages `release_ready: false`.

The core ZIP intentionally excludes `mpv-2.dll` and the build-time `mpv.lib`. The manifest pins the upstream `ben-ic/libmpv-win64` static release and the exact runtime DLL checksum; setup downloads and verifies that DLL separately before first launch. The core ZIP is an installer payload, not a standalone or portable distribution. Do not offer or use it as a manual extraction package.

### Building the online installer

The online installer is built with [NSIS 3.13](https://nsis.sourceforge.io/Download). NSIS uses its zlib compressor for this project. Its core installer system is licensed under the zlib/libpng license, which permits commercial use; the NSIS license also identifies separate terms for optional bzip2 and LZMA compressors, so this script deliberately uses zlib.

After creating the core package and manifest, run the following from a Windows development machine with NSIS installed and `makensis.exe` available on `PATH`:

```powershell
.\tools\build-installer.ps1
```

The build script validates the package hash and pinned libmpv metadata, compiles `Tri_Player_Setup_x64.exe`, and adds the setup asset's size and SHA-256 to `release-manifest.json`. For a local package created with `-AllowDirtyWorkingTree`, use `-AllowTestPackage`; the resulting installer is only a build test and cannot install until its exact versioned assets have been published to GitHub Releases.

After both scripts finish, the files to attach to the GitHub release are `Tri_Player_Setup_x64.exe`, `Tri_Player_Core_Windows_x64.zip`, and `release-manifest.json`. Upload the three files from the top level of the `release/` directory. Do not upload `release/staging/`; it is an optional intermediate copy created by `package-release.ps1 -KeepStaging`. GitHub creates the source-code archives automatically.

The installer is per-user and defaults to `%LOCALAPPDATA%\Programs\Tri_Player`; it does not require administrator elevation. It downloads the version-pinned core ZIP and libmpv runtime, verifies their SHA-256 values, validates the x64 PE files, and then swaps the staged application into place. It preserves unknown files in an existing Tri_Player folder and does not modify `%LOCALAPPDATA%\Tri_Player`. To migrate settings from a legacy portable folder, select that existing extracted folder as the install directory; setup does not search the computer for portable folders. If the Microsoft Visual C++ x64 runtime is missing or older than the compiler toolset requires, setup asks permission to download the latest supported runtime from Microsoft and verifies its Authenticode signature before starting it. Setup creates a Start Menu shortcut, optionally creates a desktop shortcut, and registers the app in the current user's Windows installed-apps list. Chrome and SteamVR remain optional and are not installed by setup. An internet connection is required to download the release files and runtime.

Uninstall removes installer-owned program files and shortcuts. It keeps `%LOCALAPPDATA%\Tri_Player` and known legacy settings files by default; the uninstaller provides a separate opt-in checkbox to remove user data, including the MangaCache, Chrome profile, AI runtime, and legacy settings copies.

### Installing an official Windows release

1. Open the [Tri_Player GitHub Releases page](https://github.com/KiirooLabs/Tri_Player/releases).
2. Download `Tri_Player_Setup_x64.exe` from the release you want and run it.
3. Choose the installation directory. The default is `%LOCALAPPDATA%\Programs\Tri_Player`.
4. Optionally select the desktop shortcut during setup. A Start Menu shortcut is created automatically.

The online installer downloads the matching core package and pinned libmpv runtime, verifies them, and installs the application. Setup checks the Microsoft Visual C++ x64 runtime and offers to install it when required. The core ZIP and release manifest are supporting release assets; the core ZIP is not intended to be extracted and launched manually. GitHub's automatically generated source archives are not application installers.

### Release source and licensing

Each release should identify the exact Git commit from which its binaries were built. Release notes should link to the corresponding source revision.

Tri_Player application source is available in this repository under the GPL-3.0-only license. Third-party components retain their own licenses and source-distribution obligations. The project source repository alone does not replace corresponding-source requirements for separately bundled third-party binaries.

See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and `THIRD_PARTY_LICENSES/` for third-party information. Any required corresponding source, build materials, modifications, and additional notices must be made available as required by the applicable licenses before binary distribution.

The optional Depth Anything V2 Small integration is implemented, but its Python runtime and model checkpoint are not bundled in the source tree or release executable. The app installs them on demand under `%LOCALAPPDATA%\Tri_Player\AI\DepthAnythingV2\`; the small installer and worker scripts are shipped under `resources/ai/`. The model, checkpoint, Python packages, PyTorch build, and bootstrap tool retain their own licenses and are not relicensed under Tri_Player's GPL-3.0-only license. See [docs/AI_MODELS_AND_LICENSES.md](docs/AI_MODELS_AND_LICENSES.md) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## License

Copyright (C) 2026 Tri_Player contributors.

Tri_Player application code is licensed under the **GNU General Public License version 3 only (GPL-3.0-only)**. You may redistribute and modify the covered code under the terms of that license. The complete license text is in [LICENSE](LICENSE). This project is provided without warranty; see the license for the full warranty disclaimer and terms.

Third-party components are subject to their own licenses and notices, summarized in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Their applicable license texts and copyright notices must be preserved. The optional Depth Anything V2 Small model and its downloaded runtime remain separately licensed and are not relicensed under GPL-3.0-only; see [AI model licensing and integration notes](docs/AI_MODELS_AND_LICENSES.md).

Tri_Player is an independent Windows media player and VR companion for Kiiroo-compatible devices, maintained by KiirooLabs.
This project is separate from the Nintendo Switch homebrew application TriPlayer by tallbl0nde. The two projects are independently developed and are not affiliated with one another.

### libmpv package and bundled dependencies

Tri_Player uses the Windows x64 libmpv package published at [ben-ic/libmpv-win64](https://github.com/ben-ic/libmpv-win64), specifically the `v0.41.0-da4789c-static` release.

The package's release information identifies bundled supporting libraries including FFmpeg, libass, libplacebo, zlib, HarfBuzz, FreeType, and FriBidi. These components retain their individual licenses and applicable source-distribution requirements.

The package repository is the reference for the selected Windows build, its dependency information, and available package materials. Refer to the respective upstream projects for component source code and licensing information. The package repository should not be assumed to contain all corresponding source files or independently satisfy every redistribution requirement.

See [third_party/mpv/README.md](third_party/mpv/README.md) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for further details.

## In-app update checker and installation

Open **Help → Check for Updates** to query the public GitHub Releases list. The request runs on a worker thread so the main application remains responsive. Stable builds ignore prereleases; beta and development builds can see both stable and prerelease versions. The checker compares semantic versions and displays the available version, channel, publication date, and release notes.

Successful results are cached in `%LOCALAPPDATA%\Tri_Player\update_check.json` for 24 hours. Select **Check Again** to bypass the cache and query GitHub immediately. The checker does not silently install updates.

In-app installation is enabled only when the running executable is in the directory registered by the Tri_Player installer. Portable and development copies can open the release page on GitHub but cannot start an in-app installation. The selected GitHub release must contain `Tri_Player_Setup_x64.exe` with a valid GitHub-provided SHA-256 digest. The updater downloads the installer to a temporary directory, checks its size, x64 PE architecture, and SHA-256 digest, and only then offers **Install and Restart**.

After the user confirms **Install and Restart**, Tri_Player launches the verified setup executable with `/TRIPLAYERUPDATE` and performs its normal orderly shutdown. Update-mode setup waits for the player process to exit before replacing the installed files. A normal manual installer launch instead asks the user to close the running application and offers retry/cancel behavior.
