# Third-party dependencies

Third-party source and binary dependencies are organized here. Nothing in this
directory is tracked by git except this file and `mpv/README.md` (see
`.gitignore`); you create the rest locally by following the build steps in the
repository-root `README.md`.

```text
third_party/
  imgui/   Dear ImGui source (v1.91.9b) used by the desktop UI; clone it here
  mpv/     Windows libmpv package (mpv.lib + mpv-2.dll); see mpv/README.md
```

From the repository root, clone the pinned Dear ImGui version with:

```powershell
git clone --branch v1.91.9b --depth 1 https://github.com/ocornut/imgui.git third_party/imgui
```

GLFW 3.4, IXWebSocket v12.1.0 and nlohmann/json 3.12.0 are fetched by CMake. On
Windows, the Khronos OpenXR SDK (release-1.1.65) is also fetched by CMake.
When `TRI_PLAYER_ENABLE_LIBMPV=ON`, CMake fetches the matching
mpv public headers and links the package under `third_party/mpv/`. These
FetchContent downloads belong in the generated CMake build tree, not in the
vendored source layout.

Generated build output and caches are not third-party source dependencies and
should be excluded from source archives. Keep the license and notice files
provided with each dependency; see the repository-root `THIRD_PARTY_NOTICES.md`
for the project-level dependency summary.

The optional Depth Anything V2 Small runtime and checkpoint are installed on
demand by the application. The model, managed Python installation, virtual
environment, and downloaded packages live under the user's LocalAppData
directory, not in this source tree or the CMake build tree. CMake copies the
installer and worker scripts from `resources/ai/` beside `Tri_Player.exe`; keep
that directory in release packages so the feature can be installed later. Do
not vendor model weights or Python environments into a release unless their
exact licenses and redistribution requirements have been reviewed. See
[`docs/AI_MODELS_AND_LICENSES.md`](../docs/AI_MODELS_AND_LICENSES.md).
