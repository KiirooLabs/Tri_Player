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

git clone --branch v1.91.9b --depth 1 https://github.com/ocornut/imgui.git .

GLFW 3.4, IXWebSocket v12.1.0 and nlohmann/json 3.12.0 are fetched by CMake. On
Windows, the Khronos OpenXR SDK (release-1.1.65) and the Valve OpenVR SDK
(v2.15.6, used only by the `Tri_Player_SteamVR_Keyboard` helper) are also
fetched by CMake. When `TRI_PLAYER_ENABLE_LIBMPV=ON`, CMake fetches the matching
mpv public headers and links the package under `third_party/mpv/`. These
FetchContent downloads belong in the generated CMake build tree, not in the
vendored source layout.

Generated build output and caches are not third-party source dependencies and
should be excluded from source archives. Keep the license and notice files
provided with each dependency; see the repository-root `THIRD_PARTY_NOTICES.md`
for the project-level dependency summary.
