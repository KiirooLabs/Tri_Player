# Third-party notices

Tri_Player's application code is distributed under the GNU General Public License, version 3. See the repository-root `LICENSE` file. The notices below summarize third-party components used by the current CMake configuration, including the optional libmpv backend and dependencies fetched at configure time. Each component's own license file and file-level notices remain authoritative.

## Dear ImGui

- Project: <https://github.com/ocornut/imgui>
- Source location: `third_party/imgui/`. This is a local checkout that `.gitignore` excludes from version control; keep `LICENSE.txt` with it whenever the source or a build is distributed.
- Version in the vendored headers: 1.91.9b
- License: MIT
- License text: `third_party/imgui/LICENSE.txt`
- Copyright: 2014–2025 Omar Cornut

## GLFW

- Project: <https://github.com/glfw/glfw>
- CMake source pin: tag `3.4` (fetched by `FetchContent`).
- License: zlib/libpng-style permissive license.
- License text: `LICENSE.md` in the fetched GLFW source tree.

The GLFW notice requires retaining its copyright and permission text and marking modified source versions as modified.

## Khronos OpenXR SDK

- Project: <https://github.com/KhronosGroup/OpenXR-SDK>
- CMake source pin: `release-1.1.65` (fetched on Windows builds).
- The loader is built statically; OpenXR runtime selection is provided by the system/runtime installation.
- License information: the fetched source tree's `LICENSE`, `COPYING.adoc`, `LICENSES/`, and per-file SPDX or adjacent license metadata.

OpenXR uses more than one license. The main API headers, XML registry, and loader source include files dual-licensed `Apache-2.0 OR MIT`; other headers, build tools, and utilities may be Apache-2.0; specification/reference documentation is generally CC-BY-4.0; and some adopted files retain their original licenses. **Use the exact per-file metadata as the authority.** Do not treat the entire SDK as covered by a single license merely because the repository contains an Apache-2.0 `LICENSE` file.

## IXWebSocket

- Project: <https://github.com/machinezone/IXWebSocket>
- CMake source pin: tag `v12.1.0` (fetched by `FetchContent`).
- License: BSD-3-Clause.
- License text: the `LICENSE.txt` file in the fetched source tree.
- Used for the Chrome DevTools Protocol client and the local Buttplug WebSocket server. It is configured without TLS and without zlib, so no OpenSSL or zlib notices are needed for it; both endpoints are loopback-only.

## nlohmann/json

- Project: <https://github.com/nlohmann/json>
- CMake source: release `v3.12.0` (`json.tar.xz`, fetched by `FetchContent`).
- License: MIT.
- License text: the `LICENSE.MIT` file in the fetched source tree.

## libmpv and its Windows package

- Upstream project: <https://github.com/mpv-player/mpv>
- Upstream version used for matching public headers: `v0.41.0`.
- Selected Windows x64 package: <https://github.com/ben-ic/libmpv-win64/releases/tag/v0.41.0-da4789c-static>
- Package maintainer and dependency information: <https://github.com/ben-ic/libmpv-win64>
- Local package layout: `third_party/mpv/lib/mpv.lib` and `third_party/mpv/bin/mpv-2.dll`.
- Upstream mpv license: GPL-2.0-or-later.

The libmpv backend is optional and is enabled with `-DTRI_PLAYER_ENABLE_LIBMPV=ON` (the CMake option defaults to `OFF`). The selected package release notes state that FFmpeg, libass, libplacebo, zlib, and other supporting libraries are statically linked into `mpv-2.dll`. These components retain their individual licenses and notice obligations; the mpv license alone does not represent the full package's licensing.

The package maintainer's README identifies FFmpeg, libass, libplacebo, HarfBuzz, FreeType, and FriBidi as build dependencies. The selected static release also identifies zlib and confirms that dependencies are statically linked into `mpv-2.dll`.

The package repository provides build information, dependency identification, and release assets. Individual dependency source code and license texts are referenced through their respective upstream projects.

Tri_Player's inclusion and redistribution of this package is undertaken in good faith, based on the package maintainer's published release, licensing, and dependency information. Reasonable efforts have been made to identify the bundled components and preserve their applicable licensing and notice information.

For further inquiries or requests for clarification concerning the Windows package, its bundled components, dependency versions, build configuration, corresponding source code, or available build materials, please refer to the package maintainer:

- Package maintainer: <https://github.com/ben-ic/libmpv-win64>

The package maintainer's repository is the primary reference for package-specific build composition and dependency information. Individual bundled components remain subject to their respective upstream licenses and applicable redistribution requirements.

See `third_party/mpv/README.md` for the package selection and installation details.

- Verified release asset SHA-256:
  - `mpv-2.dll`: `3f0d7693fc9689d733b507d264d1acfaf3be0863b92b5043d6ce210f73b5363e`
  - `mpv.lib`: `488ed297e4a75b468a6993605cf4624dc316eae0ec71700a9459f686abd2fd27`

## Optional Depth Anything V2 Small model and runtime

Tri_Player now implements an optional local depth-inference path using the official Transformers checkpoint **Depth Anything V2 Small**. The model and its weights are not bundled in the application source or release executable; the user can install them on demand from the app's **Depth** menu. The application package does include two bootstrap resources, `resources/ai/depth_anything_v2_install.ps1` and `resources/ai/depth_anything_v2_worker.py`; CMake copies them beside `Tri_Player.exe`, and release archives must preserve that directory structure. The downloaded model and isolated Python environment are installed under `%LOCALAPPDATA%\Tri_Player\AI\DepthAnythingV2\`.

The Depth Anything V2 upstream repository and selected Small checkpoint are identified as **Apache-2.0**. The installer is pinned to `depth-anything/Depth-Anything-V2-Small-hf` revision `5426e4f0f36572d16453bbda7a8389317b1bef99`, with `model.safetensors` verified against its expected SHA-256. The upstream project identifies Base, Large, and Giant checkpoints as **CC BY-NC 4.0**; those variants are not downloaded or offered by the current application.

The installer acquires uv 0.13.14, managed CPython 3.12.16, PyTorch 2.15.0, Transformers 5.27.0, SafeTensors 0.8.0, Pillow 13.0.0, Hugging Face Hub 2.7.0, and NumPy 2.5.5. PyTorch's accelerator-specific packages are selected automatically. It records the resolved Python package versions and a package-metadata inventory, verifies the model checkpoint, and runs an inference smoke test before the app considers the installation ready. This package inventory is not a complete SBOM or a legal audit of every transitive or CUDA/XPU runtime component.

The model, interpreter, bootstrap tool, Python packages, and accelerator runtimes retain their own licenses and redistribution obligations; managing or launching them from Tri_Player does not automatically relicense them under GPL-3.0-only. The inference worker runs as a separate Python process and communicates with C++ through pipes. Process separation is an architectural risk-reduction measure, not a legal guarantee that every distribution combination is independent or redistributable. Before shipping downloaded components, verify exact versions, attribution, license texts, corresponding-source obligations, model-card terms, and platform-specific runtime conditions.

ComicsDepth, SAM 2, LaMa, the larger Depth Anything V2 checkpoints, and training datasets are not current dependencies and are not downloaded by the installer. The current integration and its remaining licensing caveats are documented in [docs/AI_MODELS_AND_LICENSES.md](docs/AI_MODELS_AND_LICENSES.md).

## Protocol references

The PowerShot driver's protocol is based on the Intiface/Buttplug `kiroo-powershot` device handler (see the comment at the top of `src/devices/powershot/powershot_engine.c`), and the local live-input server implements the Buttplug MessageVersion 3 WebSocket protocol. The Buttplug and Intiface projects are distributed under the BSD-3-Clause license. If any of their source text was copied rather than only the protocol facts, retain their copyright notice; otherwise this entry is an acknowledgment.

## External programs (not distributed)

The Browser panel launches the user's own installed Google Chrome (located via the registry or standard install paths, or a user-selected `chrome.exe`) with a private profile. Chrome is not bundled with or redistributed by Tri_Player and remains under Google's terms. Likewise, OpenXR runtimes and SteamVR are provided by the user's system.

## Windows platform libraries

The Windows application also links platform APIs/libraries such as Win32, WinRT (`WindowsApp`), OpenGL, WinMM, Direct3D 11 / DXGI, the Windows Imaging Component (`windowscodecs`), WinHTTP, Winsock (`ws2_32`), and Windows.Graphics.Capture. These are provided by the Windows SDK / operating system rather than vendored as third-party project source in this repository.