# Tri_Player architecture

Tri_Player is a Windows desktop media player with optional OpenXR headset output and BLE device control. The current desktop application combines video playback and still-image browsing, projection and stereo-format controls, a floating VR control panel, an embedded Chrome-based Browser panel (desktop and VR), funscript playback for the Keon 2 and PowerBlow, live position input from a local Buttplug client, and video-derived motor selection for PowerShot. The image path also includes an optional local Depth Anything V2 Small worker and a six-layer 2.5D manga renderer. OpenXR see-through mode adds alpha-blended chroma-key compositing when the active runtime supports it.

The project builds one application executable:

- `Tri_Player.exe` (CMake target `Tri_Player`): the GLFW, Dear ImGui, OpenGL, media, desktop UI, browser, networking, and OpenXR-capable application. CMake also builds internal static libraries for shared core, BLE, and ImGui code; these are not separate executables.

Key module boundaries:

- Device drivers do not include UI code or call one another.
- `net/live_input` is the one module that calls several drivers (Keon, PowerBlow, PowerShot) directly; it also calls into `script_playback` to arbitrate control (see [Live Buttplug input](#live-buttplug-input)).
- `browser/` owns Chrome lifecycle, CDP, capture, and the desktop/VR Browser surfaces. Its hidden manga-reader path integrates with `ai/depth_inference`, `media/image_viewer`, and `media/manga_scene_renderer`; Browser session startup also starts the loopback Buttplug server. It does not call device-driver APIs directly.
- `update/` owns GitHub release discovery, cached update metadata, verified installer downloads, and the handoff to the separate Windows installer.
- The Keon uses `ble_backend.h`, the existing single-device low-latency path.
- PowerBlow and PowerShot use `ble_aux.h`, with separate `BleAuxConnection` handles backed by a shared auxiliary scanner/pool.
- BLE backends do not depend on the device drivers or funscript parser.
- There is not yet a common polymorphic device-driver interface. The drivers expose device-specific C APIs.
- Includes are rooted at `src/`, for example `#include "devices/keon2/keon2_engine.h"`.

## Application and frame ownership

`main.cpp` calls `app_run()`. The desktop application creates the GLFW window and OpenGL context and drives the frame loop in `app.cpp`.

The UI/render thread owns:

- GLFW and the main Dear ImGui context;
- all OpenGL calls and the context used by libmpv rendering;
- desktop VR-preview rendering;
- OpenXR frame submission and panel swapchain drawing;
- GPU-to-CPU analysis readback setup/collection.

`vr_ui_render()` runs before the desktop ImGui `NewFrame`. When an OpenXR session is running, it switches to a separate ImGui context and draws the floating panel into its own OpenXR quad-layer swapchain. The regular desktop ImGui context is restored before the desktop UI is drawn. The panel and desktop windows share relevant draw routines/state, but the panel is not a desktop overlay texture.

`shutdown_application()` keeps the OpenGL context current while it stops the depth inference and installer processes, Browser/Chrome workers, and OpenXR session, then releases the manga scene renderer and still-image texture before destroying the context. The temporary Browser manga cache is cleared during this orderly shutdown path.

`media_player_update()` publishes a value-copy media-state snapshot. Playback and analysis workers consume this snapshot rather than reading mutable UI-owned `MediaPlayerState`. UI callbacks submit media/device commands; they do not perform device GATT operations.

On Windows, GLFW's normal event polling can remain inside the operating system's modal window-resize loop. `app.cpp` therefore also draws a frame from the GLFW window-refresh callback and guards `draw_frame` against re-entry.

## Media playback and script scheduling

The media browser lists videos from selected drives/folders, displays Windows-generated thumbnails, marks videos with a same-name `.funscript` sidecar, and stores saved folders in `bookmarks.txt` under `%LOCALAPPDATA%\Tri_Player\`. Website bookmarks for the Browser panel are stored separately in `browser_bookmarks.txt` in the same user-data directory. These files are user state and are kept separate from the installed program files. Paths use `std::filesystem::path`; conversion to UTF-8 is done at API boundaries so non-ANSI filenames remain usable. Audio output and video-format controls are available from the desktop UI / Video Settings panel.

The desktop **View → Fullscreen** command and double-click fullscreen gesture target the monitor currently occupied by the application window. When the window spans multiple displays, the monitor with the largest window overlap is selected (the window-center monitor breaks ties); if the window is fully off-screen, the nearest monitor is used. Exiting fullscreen restores the original window position and size. The desktop UI also persists its main ImGui layout in `imgui.ini` by default. Its **Video Settings → Interface → GUI scale** control scales desktop text, widget spacing, and fixed-size desktop panels from 75% to 300%, providing extra headroom for high-DPI and 4K displays. The slider keeps a temporary value while dragged and applies the new scale only after release, avoiding repeated style/font rescaling during the interaction. As a backup when the settings controls are clipped or off-screen, **Ctrl + mouse wheel** changes the desktop GUI scale in 5% steps; fractional wheel input is accumulated, and using the shortcut automatically brings the Video Settings popup back into view. After a slider or Reset change, a centered confirmation modal asks whether to keep it or revert; the modal is rendered using the previous GUI scale so it remains readable and easy to operate after a large scale change. The Video Settings popup remains open as the modal's parent and stays visible behind the prompt, allowing the user to inspect whether the newly scaled settings panel is clipped or extends off-screen before keeping or reverting the change. Ctrl+wheel is an emergency shortcut and applies each 5% change immediately without opening the confirmation modal; it still brings Video Settings into view so the user can inspect the result. The GUI scale is session-only and always starts at 100% on each launch; changing it does not create or update a preference file. The shortcut is available only while the desktop application window is focused and no text input is active; without Ctrl held, the mouse wheel retains its normal behavior (including desktop VR-preview FOV adjustment). The scale does not affect the video texture or the independently rendered OpenXR panel/headset output. The unknown-format Mono fallback is a session-only Video Settings toggle: it starts Off on every launch and is never read from or written to a preference file.

When a video is opened, `script_playback_load_for_video()` looks for a same-basename `.funscript` file. The video loads paused; the user starts playback explicitly. The script is parsed into actions and copied to the Keon driver. If there is no sidecar, the UI reports that no script was found; the funscript-driven Keon/PowerBlow outputs do not have script data to follow (PowerBlow remains released). PowerShot's current video-analysis mode is independent of a sidecar funscript.

A playback scheduler worker wakes approximately every 4 ms and samples the published media clock. It:

1. calls `keon2_clock(media_ms, playing)` so the Keon interpolates and schedules its own commands against media time;
2. resolves the current funscript position and sends that target to PowerBlow;
3. sends a neutral/top position to PowerBlow when playback is not active.

While live Buttplug input is active the scheduler stops publishing the media clock to the Keon and the auxiliary devices (see [Live Buttplug input](#live-buttplug-input)). The scheduler uses media time, not elapsed wall-clock guesses, so pause, seek, and scrub are reflected in the next update. Keon handles its own measured write-to-motion compensation and segment timing. PowerBlow derives its suction state/intensity from the current interpolated position and has its own timed release logic. See the device pages for protocol-specific behaviour.

## Still-image browsing and manga depth scenes

The desktop and VR media explorers have an **Images** mode alongside video browsing. Image entries are selected from the current folder and opened by `image_viewer.*`, a separate Windows Imaging Component (WIC) decoder and OpenGL texture owner. It does not create, pause, or control an mpv instance, so still-image viewing is independent of the optional libmpv video backend. The loader decodes the first WIC frame to RGBA and checks the image against the current OpenGL maximum texture size. The explorer filters by common raster extensions (PNG, JPEG, BMP, GIF, TIFF, ICO, WebP, HEIC/HEIF, AVIF, and JPEG XR/WDP variants); actual decoding still depends on the WIC codecs available on the Windows installation. Multi-frame formats currently display their first frame. Generated `*_depth.png` files are omitted from normal image browsing.

Images are presented as Perspective + Mono with automatic aspect handling. In OpenXR the first image establishes a world-space image anchor; replacing it keeps that anchor. Either controller's horizontal thumbstick can move to the adjacent filename-sorted image in the same folder. Navigation is edge-triggered and must return to the neutral range before another step; it does not wrap past the first or last image.

### Depth model installation and inference

The desktop **Depth** menu installs the single supported model, **Depth Anything V2 Small**, on demand. The build copies `resources/ai/depth_anything_v2_install.ps1` and `resources/ai/depth_anything_v2_worker.py` beside the executable; both files must remain under `resources/ai/` in a release package. The installer launches a separate PowerShell process and creates a private managed CPython 3.12.16 environment with uv 0.13.14, PyTorch 2.15.0, Transformers 5.27.0, SafeTensors 0.8.0, Pillow 13.0.0, Hugging Face Hub 2.7.0, and NumPy 2.5.5. PyTorch's accelerator package is selected automatically; the worker chooses CUDA first, then XPU, then CPU. A successful install records the resolved `pip freeze`, dependency metadata inventory, model hash/revision, selected device, and a synthetic-image inference smoke-test result in its manifest. This is a per-install package inventory, not a complete legal SBOM or redistribution audit.

The downloaded environment and model live under `%LOCALAPPDATA%\Tri_Player\AI\DepthAnythingV2\`; installer and inference logs are stored under `%LOCALAPPDATA%\Tri_Player\AI\`. No system Python is required. The checkpoint is the official Transformers repository `depth-anything/Depth-Anything-V2-Small-hf`, pinned to revision `5426e4f0f36572d16453bbda7a8389317b1bef99`. The installer verifies the expected model file size and SHA-256 before it marks the setup ready.

When Depth is enabled, the app starts a long-lived Python worker process and leaves the model loaded while the feature remains enabled. C++ and Python communicate through standard-input/standard-output pipes using line-delimited JSON requests and status messages; worker diagnostics are written to the inference log. The child process is placed in a Windows Job object configured to terminate its process tree when the job closes. Turning Depth off terminates the worker and releases its model/GPU allocations. The installer uses the same process-containment pattern so application shutdown can stop an active install.

Each local source image produces a sibling `<source-stem>_depth.png` 16-bit grayscale map at the source dimensions. A saved map can be reused when it is a valid 16-bit grayscale PNG, has matching dimensions where those are known, and is at least as recent as the source file. Opening a generated `_depth.png` displays it as a normal image but does not recursively request another depth map. The Depth master control can load the model ahead of the next image; with an image already open it queues that image immediately.

Inference has one active request and one pending slot. A new page does not cancel the active inference; it replaces the pending request so the newest queued page is processed next. Duplicate active/pending paths are suppressed. The worker may still finish and save a depth map for the older page, but the app only promotes a result to the visible 2.5D scene when the completed request's `input_path` matches the image currently open. This prevents a late result for a page that has already been replaced from taking over the headset view. Disabling Depth is the cancellation path for active inference; it terminates the worker process. This is not per-request cooperative cancellation.

### Browser manga capture and page navigation

The VR Browser exposes **Enable Depth** when Depth is enabled and the page inspector has accepted an image candidate. `cdp_client_inspect_page_images()` inspects DOM `<img>` elements, including `currentSrc`, `src`, responsive `srcset` and `<picture>` sources, and common lazy-load attributes. It records the browser page URL, natural and displayed dimensions, visible/viewport state, element position, and descriptive DOM metadata. Candidate ranking is heuristic: it favours loaded, visible, large, tall/portrait page-like images and down-ranks small or likely decorative assets. A candidate is selectable only when the image is complete, has decoded natural dimensions, has a usable source URL, and clears the ranking threshold. Lazy-load attributes are recorded for diagnosis/retry, but a placeholder without decoded dimensions is not selected as the page image.

Inspection results carry the URL of the page from which they were obtained. Before using a result, the Browser checks that this URL still matches the current page; capture callbacks also carry a generation value so superseded work cannot replace a newer capture state. For HTTP(S) images, the original image response body is retrieved through the Chrome DevTools Protocol network request record. `blob:` and `data:` page-context sources are extracted through the page. This path captures the image bytes, not a Browser screenshot. It supports common DOM image elements and source variants; it is a heuristic reader integration, not a site-specific adapter, and canvas-only readers or unusual page layouts may not expose a selectable image. No broad compatibility claim is made for untested reader sites.

Captured originals are saved under `%LOCALAPPDATA%\Tri_Player\MangaCache\`, grouped by source host/path and keyed by a hash of the image URL. MIME type determines the retained image extension where recognised. A cached original can be reused during the application session; the Browser clears this manga cache during orderly application shutdown.

After the first manual capture, the hidden Browser reader continues inspecting subsequent pages while its auto-view mode and Depth remain enabled. A newly captured image opens flat immediately while inference runs. The scene is promoted automatically when its matching depth map is ready. Controller horizontal thumbstick input clicks the left or right side of the displayed page in the Browser to turn the reader page; the page-turn input is locked while the new image is being captured and prepared. Capture/inference failures and scene-preparation timeout paths leave the flat image available and release the navigation lock so the reader can recover. While auto-view is active and Depth remains enabled, hiding the Browser panel or using its close action only hides the panel; the hidden reader continues running. Disabling Depth ends auto-view and releases any page-change wait. With auto-view inactive, closing the Browser clears its view state and stops capture, while the dedicated Chrome process remains under application lifecycle management until shutdown.

### 2.5D layer renderer

`manga_scene_renderer.*` loads the source image and its 16-bit grayscale depth map through WIC, requires matching dimensions, and rejects images over 8 megapixels or beyond the GPU texture limit. It partitions source pixels into six depth bins and creates six RGBA textures whose alpha masks isolate the corresponding pixels. The masks overlap by a two-pixel neighbourhood to reduce visible gaps between adjacent layers. The OpenXR renderer draws these planes at different distances relative to the tracked eye and the image's world anchor. The base image plane is 2.4 m from the viewer with a 2.4 m base height; depth strength ranges from 0 to 0.30 m and defaults to 0.30 m. When a scene exists, the desktop Depth menu and VR playback bar expose a 2.5D layer toggle, a depth-strength slider, and a return-to-flat-image action. The slider is disabled while the scene is set to flat.

This is an approximate six-plane parallax effect driven by monocular depth estimates. It is not a reconstructed mesh, a semantic segmentation system, or a full 3D scene: the renderer does not synthesize hidden background pixels, so occlusion boundaries and regions that the depth model misclassifies can remain visible as artefacts. If scene preparation fails or a request is not yet complete, the original flat image remains available.

## BLE device lifecycle and threading

Each driver owns its ongoing BLE I/O on a worker thread:

- **Keon 2:** uses the primary `ble_backend` and retains its own worker for command writes, status reads, calibration, battery polling, and disconnect handling.
- **PowerBlow:** uses one `BleAuxConnection` and a worker for intensity/release writes, battery reads, and notification consumption.
- **PowerShot:** uses one `BleAuxConnection` and a worker for motor writes, battery reads, and notification consumption.

The desktop Devices window has a separate serialized device-operation worker for connect/disconnect requests. It copies the selected scan result before queuing the operation and publishes completion back to the UI. This prevents long GATT connection operations from blocking the render loop. PowerBlow and PowerShot share one auxiliary scanner, so their scans are mutually exclusive; Keon scanning uses the separate primary path. The desktop remembers selected devices in `devices.ini` under `%LOCALAPPDATA%\Tri_Player\` and attempts an ordered auto-connect pass (PowerBlow, PowerShot, Keon) against those remembered identities. On first startup, an older `devices.ini` under `%APPDATA%\Tri_Player\` or in the previous working/executable directory is copied into the new user-data directory when no destination file exists. If a remembered device is not found before the scan stage times out, the pass moves on.

The desktop device cards expose scan/connect/disconnect and live state. The Keon card includes a manual position slider and battery; PowerBlow displays current position, requested intensity, battery, release/cooldown state; PowerShot shows battery and a toggle for its desktop video-analysis debug overlay. That overlay can appear over normal desktop playback or the optional desktop VR projection preview, but is never part of the OpenXR headset image. The playback bar provides the PowerBlow and PowerShot maximum-intensity controls. Keon calibration/lead-trim and PowerShot manual/funscript-position modes remain available through driver APIs, but are not exposed as controls in the current desktop UI.

## PowerShot video analysis

In the current desktop mode, video analysis chooses which motor is enabled, while Keon position independently controls intensity. When PowerShot is connected and a video is loaded and playing, `script_playback_update_analysis()` requests a 160×90 RGBA sample about every 200 ms. `video_format_analysis_rect()` selects the full Mono picture, left half of Side-by-Side, or top half of Top-Bottom, cropped from the aspect-fit video rectangle so letterbox bars are excluded. When diagnostic logging is enabled, the selected rectangle is recorded in the media log when analysis runs.

The analysis worker classifies skin-like colour pixels, counts coverage independently for the full frame and each horizontal half, computes their horizontal centroid, and smooths the centroid over a short three-frame history. Both motors are selected when either (1) skin-like pixels cover at least 92% of the complete sample and at least 88% of each half, or (2) a usable match with at least 2% skin-like coverage has a smoothed centroid inside the 0.46–0.54 centre window, inclusive. The centre window intentionally activates M1 and M2 together; it does not retain a previous side. A smoothed centroid below 0.46 selects only M1, while one above 0.54 selects only M2. Less than 2% skin-like coverage (fewer than 288 of 14,400 pixels) selects neither motor and resets centroid history, so stale detections cannot keep a motor selected. The current implementation also has a separate low-saturation/warm-colour path intended to handle common illustrated skin tones. This is a heuristic, not semantic person/object recognition. Output intensity is `((100 - keon_position) * max_intensity) / 100`, rounded to the nearest integer before the driver's active-level mapping; Keon position 100 is off. The one PowerShot Max Intensity slider is a shared ceiling for either or both selected motors.

The frame path is latest-frame-wins: there is at most one pending CPU analysis frame, and stale work is dropped instead of queued. The normal GPU readback path uses three Pixel Buffer Objects (PBOs) and fences. The render thread queues transfers and polls them with a zero timeout; the analysis worker receives the completed RGBA data. If PBO/sync support is unavailable or fails, the player falls back to synchronous readback. OpenGL calls remain on the render thread. Pending readbacks and stale analysis state are cleared when playback pauses, seeks, a video is replaced, PowerShot disconnects, or dimensions change.

## Live Buttplug input

`net/buttplug_server.*` runs a local WebSocket server (default port 12345, `buttplug_server::kDefaultPort`) that speaks Buttplug MessageVersion 3. The Browser starts this endpoint as part of Browser-session startup; it remains available until application shutdown. It binds to loopback only; IPv4 and IPv6 listeners are attempted independently so `localhost` works either way. It presents one simulated linear stroker (device index 0, named after `KEON_DEVICE_NAME`) and accepts `LinearCmd` (position 0.0–1.0, duration 1–60000 ms), `StopDeviceCmd` and `StopAllDevices`. WebSocket callbacks run on an IXWebSocket worker thread and only hand work off; they never perform BLE I/O.

`net/live_input.*` consumes those callbacks and runs its own position worker. On the first live command it:

1. calls `script_playback_set_live_input_active(true)`, so the playback scheduler stops publishing the media clock to the devices;
2. suspends the Keon's internal script scheduler (`keon2_script_suspend()`) and starts moving it with `keon2_move()` using the speed byte needed to reach each target in the requested duration;
3. feeds the interpolated position to PowerBlow (`powerblow_set_keon_position()`) and PowerShot (`powershot_set_keon_position()` and `powershot_set_browser_keon()`) as reference inputs only. Their own intensity mapping, release/cooldown logic and Max Intensity ceilings still apply.

On Stop, disconnect, or shutdown, the Keon is held at its measured position (`keon2_hold()`) before script control is released. A user-adjustable latency trim is available through `live_input::set_latency_trim_ms()`. `live_input::initialize()` must be called after the device engines have started, and `live_input::shutdown()` before they stop.

## Browser panel

The Browser is an embedded view of a dedicated Chrome instance:

- `chrome_launcher.*` finds `chrome.exe` (registry App Paths, standard install locations, or a user-chosen path) and starts it with a private profile at `%LOCALAPPDATA%\Tri_Player\TriPlayerChromeProfile` and a loopback-only remote-debugging endpoint (`--remote-debugging-address=127.0.0.1`, port chosen by Chrome). The process is owned by a Windows Job object so it is cleaned up with the app. Chrome itself is not bundled; the user's installed Chrome is used.
- `cdp_client.*` talks to Chrome over the DevTools Protocol using IXWebSocket and nlohmann/json. Discovery, HTTP polling (WinHTTP) and WebSocket I/O stay off the UI thread. It provides navigation, mouse/keyboard/text input, viewport matching, and focused-editable-field queries.
- `browser_capture.*` selects the capture backend. Windows.Graphics.Capture (`browser_wgc_capture.*`) is preferred and is cropped to the page viewport; the CDP `Page.startScreencast` JPEG path (decoded with WIC) is the fallback. Only the newest frame is kept and the GL thread uploads it to a texture. Screencast/capture is enabled only while a Browser surface is actually visible.
- `browser_view.*` draws the panel on three surfaces: desktop, desktop fullscreen (when the page enters its own fullscreen mode), and the VR panel. While the desktop Browser is shown, the native Chrome window is kept directly behind the Tri_Player window.

In VR, the Browser is its own spatial window with a pose independent of the main VR menu. Holding the trigger on its header enters point-to-place mode: the panel follows the controller aim ray at a set depth (adjustable with the thumbstick, 0.65–4 m) and always faces the headset. Text entry uses an in-app VR keyboard drawn on the same Browser quad. It inherits the Browser window's existing physical scale; grabbing the keyboard header moves it around the user, and either thumbstick moves it closer or farther. When text entry ends, the Browser quad returns to its saved pose. The Browser also supports trigger-drag text selection in editable webpage input/textarea fields and in the address bar. The selected range is retained and visibly highlighted while the VR keyboard is open; typing replaces the selected range, while normal caret editing remains available when there is no selection. This is implemented for editable text controls, not arbitrary webpage text selection.

## GitHub update discovery and installer handoff

The **Help → Check for Updates** command asks `update_service` to query the public GitHub Releases API. The request and response parsing run on a worker thread so the UI stays responsive. Draft releases are ignored. Semantic versions are compared against the running build; the `stable` channel filters out GitHub prereleases and tags with a SemVer prerelease suffix, while `beta` and `dev` builds can consider both stable and prerelease releases. The selected release metadata includes its tag, channel, publication date, release notes, page URL, and installer asset details.

A successful result is cached in `%LOCALAPPDATA%\Tri_Player\update_check.json` for 24 hours. **Check Again** forces a fresh request rather than using the cached result. The cache is scoped to the current application version and channel.

The updater considers a copy eligible for in-app installation only when its executable directory matches the per-user install directory registered at `HKCU\Software\KiirooLabs\Tri_Player`. A portable or development executable can display the release information and open its GitHub page, but it cannot install over or register itself as a second application.

For installation, the selected release must contain an uploaded `Tri_Player_Setup_x64.exe` asset at the expected tag download URL, with a valid GitHub SHA-256 digest and a usable file size. The updater downloads the installer to a temporary directory and verifies the byte count, x64 PE architecture, and SHA-256 before exposing **Install and Restart**. It does not overwrite the running application directly.

After confirmation, the application starts the verified setup program with `/TRIPLAYERUPDATE` and proceeds through normal orderly shutdown. Update-mode setup waits for the player process to exit (up to 60 seconds) before replacing the installed files. A normal manual setup launch instead asks the user to close a running Tri_Player instance and provides retry/cancel behavior.

## Video format, desktop projection, and headset output

`VideoFormat` stores:

- **Projection:** Perspective, Fisheye, Equirectangular, Cubemap.
- **Stereo layout:** Mono, Side-by-Side, Top-Bottom.
- **Aspect:** Auto, Standard HD (16:9), Wide (21:9).
- **Content field of view:** automatic or explicit values supported by the settings panel.

When VR Mode and auto-detection are enabled, a newly opened file is inspected using filename tokens first and then conservative frame-size heuristics. Recognised tokens include common stereo/projection hints such as `LR`, `SBS`, `3DH`, `TB`, `OU`, `3DV`, `180`, `360`, `FISHEYE190`, `MKX200`, `VRCA220`, `EQUIRECT`, `CUBEMAP`, and `FLAT`. Explicit user changes are respected for the current file. The status text in Video Settings explains the detection result. With no recognised hint, the default is Equirectangular + Side-by-Side unless **Assume flat Mono (Perspective) when format is unknown** is enabled; that option changes the fallback to Perspective + Mono. Explicit filename hints take priority over this fallback. With VR Mode off, the application presents the video as flat Mono.

### Desktop projection preview

Video Settings includes **Desktop VR preview (side-by-side eyes)**. Enabling it also enables VR-format handling if it was off. The media player renders a source texture at the video dimensions (bounded by the GL maximum texture size), then `vr_preview.cpp` projects it to a side-by-side pair in the desktop window. No headset or OpenXR runtime is required. Right-drag changes yaw/pitch, the mouse wheel changes preview camera FOV, and the panel provides a reset control.

The preview supports Perspective, Equirectangular, equidistant Fisheye, and a 3×2 row-major Cubemap layout (+X, −X, +Y / −Y, +Z, −Z). Mono content is duplicated to both eyes; SBS/TB content is sampled from the corresponding source eye. When the PowerShot analysis debug toggle is enabled, its motor-selection images are drawn over this desktop preview by the desktop ImGui layer. They are not added to the source texture or OpenXR eye swapchains, and are suppressed while an OpenXR headset session is running. The full-resolution source texture can use substantially more GPU memory than a window-sized render target; an 8192×4096 RGBA8 texture is about 128 MiB before other render resources.

### OpenXR headset output

On Windows, CMake fetches the Khronos OpenXR-SDK `release-1.1.65` source and builds its loader statically. At runtime, Tri_Player uses the system-selected OpenXR runtime and requires `XR_KHR_opengl_enable` to bind to the application's existing WGL/OpenGL context. If the active runtime does not expose that extension, initialization reports that the user should select a compatible runtime (SteamVR is the intended setup).

The OpenXR frame loop waits for the predicted display time, locates the two stereo views, renders each eye to its own swapchain, and submits a projection layer. Source projection and stereo layout follow the selected `VideoFormat`. The view uses headset orientation/pose; this is a projected video surface rather than a general 6-DoF world scene.

A flat Perspective + Mono video can be locked to a world-space orientation during view manipulation so zooming and subsequent head turns do not make the flat image drift with the HMD. Other projection/stereo formats use the normal tracked view mapping. Controller-based view manipulation is implemented separately from panel placement.

### See-through AR and chroma key

The VR panel's **AR** control switches the OpenXR environment blend mode from the session's normal opaque mode to `XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND`. The option is offered only when the active runtime advertises both opaque and alpha-blend modes; otherwise the UI reports AR unavailable. The runtime/headset is responsible for showing the environment behind transparent pixels. The feature is therefore an alpha-blended media layer with chroma keying, not a camera/passthrough implementation owned by Tri_Player.

The AR settings use the same video projection renderer as the normal headset view. The user can choose a manual key colour or sample up to three background-colour areas by aiming a controller ray at the displayed video. Similarity threshold, edge softness, spill reduction, edge-connected subject protection, and a black/white matte preview tune the shader mask. These controls and sampled colours are session state; they are not persisted as user preferences. The keyer is colour-based and does not perform semantic foreground segmentation. Exit AR returns the session to its default environment blend mode.

### Floating VR control panel

The VR UI is a dedicated ImGui context rendered into an OpenXR swapchain and submitted as a quad composition layer in front of the video. It is 1600×1000 pixels and 1.70×1.0625 metres. It starts **hidden** at the beginning of every OpenXR session; the user shows it with the panel-toggle binding below. When shown it is placed roughly 1.8 m in front of the headset and slightly below its look point, and remains world-locked after placement. Each transition from hidden to visible re-anchors it to the headset’s current look direction; it does not continuously follow the headset while visible.

The panel contains the media browser, video settings, and playback controls using shared UI draw logic, plus a **Browser** button that opens the separate VR Browser window (see [Browser panel](#browser-panel)). It can be shown even when no video is loaded. Showing it pauses a playing video; hiding it resumes only when the panel itself caused the pause and the user has not issued a newer playback command or opened another file. The panel image is retained by OpenXR between redraws; the default UI redraw cap is 60 Hz and can be changed with `TRI_PLAYER_VR_UI_HZ` (1–240). `TRI_PLAYER_VR_UI=0` disables the panel.

Controller input supports the optional Valve Steam Frame interaction profile `XR_VALVE_frame_controller_interaction`, with Oculus Touch and generic/simple-controller fallbacks where exposed by the runtime:

| Action | Steam Frame binding | Oculus Touch fallback |
| --- | --- | --- |
| Toggle panel | Left D-pad Right or Right B | Left Y or Right B |
| Toggle playback | Left D-pad Down or Right A | Left X or Right A |
| Panel pointer | Aim either controller and squeeze trigger | Aim either controller and squeeze trigger |
| Scroll panel | Vertical thumbstick while pointing at panel | Vertical thumbstick while pointing at panel |

Trigger activation is analog at 0.55 or above, with a boolean select/click fallback for simple-controller profiles. Either hand can point at the panel; the active pointer follows the available ray. The ray is intersected against the panel surface up to 5 m away, with light pointer filtering for stability. A playback-toggle press works with the panel shown or hidden and also hides the panel when it was visible.

When the panel is hidden, hold a controller trigger and rotate that controller to adjust video yaw/pitch; use either controller's vertical thumbstick to zoom. This adjusts the video view, not the panel's world pose. The main VR menu does not currently provide a freehand drag-to-reposition interaction; only the VR Browser window can be repositioned (point-to-place via its header).

## Rendering and media backend behaviour

The desktop application can be built without libmpv, but video playback is provided by the optional libmpv backend. Set `TRI_PLAYER_ENABLE_LIBMPV=ON` and provide the Windows x64 package under `third_party/mpv/` to enable it; the CMake option defaults to `OFF`.

When enabled:

- libmpv properties are observed through events rather than synchronously polled every UI frame. A one-time asynchronous property resync runs on `FILE_LOADED`.
- The render callback sets an atomic update flag. The UI thread calls `mpv_render_context_update()` and renders only when `MPV_RENDER_UPDATE_FRAME` indicates a new frame, with forced renders for resize/open/load/seek and a 500 ms safety interval. Set `TRI_PLAYER_RENDER_ON_UPDATE=0` to render every UI frame.
- `mpv_render_context_report_swap()` is called on every swap by default. Set `TRI_PLAYER_REPORT_EVERY_SWAP=0` to report only swaps associated with a rendered video frame.
- `BLOCK_FOR_TARGET_TIME` defaults to 0 because the application loop is paced by vsync and reports swaps to mpv. `TRI_PLAYER_MPV_BLOCK=1` enables blocking behaviour for comparison.
- Hardware decoding defaults to `auto`; `TRI_PLAYER_HWDEC` can override it. The active decoder and any software fallback are logged when diagnostic logging is enabled.
- mpv warnings/errors are forwarded to the user-data `tri_player.log` only while diagnostic logging is enabled in Video Settings. On Windows, this is `%LOCALAPPDATA%\Tri_Player\tri_player.log`. When logging is off, the application does not subscribe to libmpv log messages. `TRI_PLAYER_MPV_LOG` controls the minimum level while enabled (default `warn`), and `TRI_PLAYER_MPV_OPTS` can supply extra `key=value;...` options.

When diagnostic logging is enabled, OpenXR frame timing is reported every five seconds. When supported, eight asynchronous OpenGL timer-query slots collect per-eye GPU timings without waiting for query completion; CPU timings are also collected. The VR preview and PBO readback paths likewise keep GL work on the context-owning render thread.

## Build and configuration

The project is Windows-oriented; the application targets and device engines use Win32/WinRT APIs. The desktop target also requires GLFW, OpenGL, Threads, Dear ImGui, IXWebSocket, and nlohmann/json, plus the OpenXR loader on Windows.

```powershell
cmake -S . -B build -DTRI_PLAYER_ENABLE_LIBMPV=ON
cmake --build build --config Release --target Tri_Player
```

`build/` is generated CMake output, not source. It can be deleted and
recreated with the configure command above; fetched GLFW/OpenXR/IXWebSocket/nlohmann_json/mpv-header
sources and generated project files will be recreated as needed.

The default CMake options are:

| Option | Default | Purpose |
| --- | --- | --- |
| `KEON_DEVICE_NAME` | `KEON2` | Keon advertised name used for remembered-device matching; set it if your unit was renamed |
| `TRI_PLAYER_ENABLE_LIBMPV` | `OFF` | Enable the libmpv media backend |
| `MPV_ROOT` | `third_party/mpv` | Windows libmpv package location |

CMake fetches GLFW 3.4, IXWebSocket v12.1.0 (built without TLS or zlib; both of its endpoints are loopback-only), and nlohmann/json 3.12.0. On Windows it also fetches OpenXR-SDK 1.1.65. When libmpv is enabled, it fetches the matching mpv public headers. The `Tri_Player` target produces the main application executable and copies the two AI installer/worker scripts to `resources/ai/` beside it. Keep that directory in release packages even when the optional AI model has not been installed; the model and Python environment are downloaded to LocalAppData on demand. See [third-party dependencies](../third_party/README.md), [AI model licensing](AI_MODELS_AND_LICENSES.md), and [third-party notices](../THIRD_PARTY_NOTICES.md).

## Diagnostics and reverse engineering

- Diagnostic logging defaults **off** on every launch. The right-aligned **Logging: OFF/ON** button beside **Detect again** in desktop Video Settings toggles it for the current session; the choice is not persisted. When off, the `app_log()` macro skips message-argument evaluation and formatting, no log-buffer lock or file write occurs, and libmpv log-message subscription is disabled. When on, module-tagged diagnostics are appended to `%LOCALAPPDATA%\Tri_Player\tri_player.log` on Windows.
- Live Buttplug input logs under the `bp` and `live` log modules (handshake, each `LinearCmd`, stop/disconnect) when diagnostic logging is enabled.
- Keon write latency/failure counts and battery are available through `keon2_get_stats()`.
- PowerBlow/PowerShot status structures expose connection, output, battery, and recent notification information.
- When diagnostic logging is enabled, PowerShot analysis logs the sample's video time, match count, overall/left/right coverage, smoothed-centroid sample count, selected side (off/left/right/both), and motor output. Async readback statistics are logged periodically. The desktop PowerShot card can toggle a desktop-only diagnostic overlay at the video's upper-right corner; it shows the analysis-selected M1/M2 state using transparent PNG resources and is suppressed in VR mode.
- When diagnostic logging is enabled, OpenXR logs runtime initialization, controller profile bindings/raw values, and per-eye frame timing. The VR UI logs panel redraw timing and slow panel renders.
- For future BLE device work, use an external BLE debugging/capture tool to record the vendor app's ATT writes, document GATT UUIDs and properties, and measure actual output/latency before implementing a driver.

## Related documentation

- [Keon 2 protocol and timing](devices/keon2.md)
- [PowerBlow R1 protocol and control](devices/powerblow.md)
- [PowerShot protocol and output modes](devices/powershot.md)
- [Third-party dependencies layout](../third_party/README.md)
- [Third-party licenses](../THIRD_PARTY_NOTICES.md)
- [AI model, runtime, and licensing details](AI_MODELS_AND_LICENSES.md)
