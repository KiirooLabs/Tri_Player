# libmpv for Windows (x64)

Tri_Player uses libmpv as its video playback engine. The integration currently
expects an MSVC-compatible Windows x64 import library and runtime DLL.

## Selected package

The selected starting package is the Windows x86_64 build from:

https://github.com/ben-ic/libmpv-win64/releases/tag/v0.41.0-da4789c-static

It provides `mpv.lib` and `mpv-2.dll`, targets `x86_64-pc-windows-msvc`, and
includes the D3D11, OpenGL, and WASAPI features. Its release notes say the
supporting libraries are statically linked into the DLL, so it does not need
additional third-party DLLs beyond Windows system libraries.

The package is built from upstream mpv. mpv is GPL-2.0-or-later, which is
compatible with Tri_Player's GPL-3.0-only licensing when the GPLv3 option is
chosen. The build dependencies retain their own licenses; review their notices
when preparing a public binary release.

## Install layout

Download the `mpv.lib` and `mpv-2.dll` files from the release and place them here:

```text
third_party/mpv/
  bin/
    mpv-2.dll
  lib/
    mpv.lib
```

The matching public headers are fetched from the upstream mpv `v0.41.0` tag by
CMake when `TRI_PLAYER_ENABLE_LIBMPV` is enabled.

## Enable the backend

From the project root, configure with:

```powershell
cmake -S . -B build -DTRI_PLAYER_ENABLE_LIBMPV=ON
cmake --build build --config Release --target Tri_Player_Desktop
```

The default is OFF so the existing UI can still be built before the external
binary package is installed. With the option OFF, the media module is compiled
as a stub and the file explorer's Open button remains disabled.


## Redistribution and notices

This package is an optional third-party binary and is not checked into this
repository. The selected build statically includes multiple supporting
components, as described in the package's release notes. Their licensing and
notice requirements are separate from mpv's license. Before shipping a
Tri_Player binary that includes `mpv-2.dll`, verify the exact package contents
and versions, collect all required copyright/license notices, and make the
corresponding source (including relevant modifications and build materials, or
source-access arrangements) available as required by each applicable license.

The repository's `THIRD_PARTY_NOTICES.md` records this outstanding release
check. This README is not a substitute for the package's complete notice bundle;
that bundle must be prepared and included with any binary distribution as
required. Keep the package release URL, exact version/tag, and hash/provenance
record with release materials.
