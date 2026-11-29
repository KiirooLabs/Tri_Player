# Kiiroo PowerShot

**Implementation status:** The BLE driver is integrated. The current desktop application uses video-frame analysis to select the motor output while a video is playing. A live-input ("browser") mode lets a local Buttplug client drive both motors from a Keon-position reference. The driver also retains manual and funscript-position APIs; the latter is used by the legacy Win32 harness, not by the current desktop playback path.

## BLE identification

- Advertised name: `PowerShot`.
- Custom service: `00001400-0000-1000-8000-00805f9b34fb`.
- TX characteristic: `00001801-0000-1000-8000-00805f9b34fb` (write).
- Battery characteristic: `00002A19-0000-1000-8000-00805f9b34fb` (read, notify).
- Writes use GATT Write Request / Write With Response.

The UUID `06f49eb9-0dca-42a8-92f0-58634cc017d0` in the Rust handler is a Buttplug protocol identifier; the actual BLE TX endpoint is characteristic `1801`.

## Output command

Each write contains the complete two-motor state:

```text
01 00 00 [MOTOR_1] [MOTOR_2] 00
```

Both motor values are in the protocol's 0–100 range. The driver writes only when one of the motor values changes. It sends zero to both motors during connection setup and again before disconnecting.

For active levels, the driver maps slider/API values 1–100 to wire values 40–100; zero remains fully off. This preserves a separate off state while accounting for the observed startup threshold. The desktop Devices panel does not expose independent manual M1/M2 controls; video analysis owns motor selection. The playback bar has one shared PowerShot Max Intensity limit.

## Current desktop mode: video-derived motor selection

When PowerShot is connected and a video is loaded and playing, the desktop application samples the video rather than requiring a `.funscript` sidecar. The analysis path:

1. Requests a 160×90 RGBA sample approximately every 200 ms.
2. Uses the current `VideoFormat` to choose the analysis region: the full image for Mono, the left half for Side-by-Side, or the top half for Top-Bottom. For stereo media, the crop is taken from the actual aspect-fit video rectangle rather than from window letterboxing. When diagnostic logging is enabled, the chosen rectangle is recorded in the media log when analysis runs.
3. Classifies skin-like colour regions (including a separate warm, low-saturation heuristic for common illustrated/anime skin colours), counts the matching pixels, and computes a horizontal centroid. A three-sample history smooths the centroid.
4. Selects motor output from the smoothed centroid when there is a usable match:

| Detected region | Motor output |
| --- | --- |
| Left side (smoothed centroid below 0.46) | M1 on, M2 off |
| Centre window (0.46–0.54, inclusive) | M1 and M2 on |
| Right side (smoothed centroid above 0.54) | M1 off, M2 on |
| Near-full-frame skin-like coverage (at least 92% of the sample and at least 88% of each half) | Both motors on |
| Less than 2% skin-like coverage (fewer than 288 of 14,400 pixels) | Neither motor; centroid history is reset |

A "usable match" is at least 2% skin-like coverage of the 160×90 sample. The centre window intentionally activates both motors together and does not retain a previous side. With no usable match, both motors are turned off and the smoothing history is discarded so a stale detection cannot keep a motor running. The near-full-frame rule is separate from the centre window. When selected, each enabled motor uses the current PowerShot Max Intensity setting scaled by the Keon position (`((100 - keon_position) * max_intensity + 50) / 100`; Keon position 100 is off); disabled motors are set to zero. This is a heuristic, not semantic person/object recognition.

The analysis worker receives the newest available frame and discards stale queued frames rather than allowing a backlog. GPU readback normally uses a three-slot Pixel Buffer Object/fence ring so the render thread queues transfers without waiting; a synchronous readback path is retained as a fallback when asynchronous readback is unavailable or fails. All OpenGL readback work stays on the render thread; pixel classification and smoothing run on the analysis worker.

Analysis is turned off and pending readbacks are discarded on pause, seek, video replacement, PowerShot disconnect, and relevant size changes. It does not run while the video is paused or no video is loaded.

## Live-input ("browser") mode

When a local Buttplug client is driving the Keon (see the live-input section of [ARCHITECTURE.md](../ARCHITECTURE.md)), `live_input` calls `powershot_set_browser_keon(position, active)`. In this mode video analysis and funscript modes are switched off and **both motors run together**, with level `(80 - position) * 100 / 80` capped by the shared Max Intensity and mapped through the same 1–100 → 40–100 wire mapping as other modes. Positions of 80 or above are off. When live input ends, `powershot_set_browser_keon(100, 0)` returns the driver to its previous behavior with both motors off.

## Retained funscript-position mode

`powershot_set_funscript_position(position, enabled)` remains available in the driver and is used by the legacy Win32 harness. In this mode, lower Keon positions request stronger output and position 100 is off:

- Positions 50–99: both motors run together.
- Positions 0–49: M1 and M2 alternate in one-second intervals, beginning with M1 when entering the alternating range.
- Position 100 or disabled mode: both motors are off.

This is not the current desktop playback mode. The current desktop app calls `powershot_set_video_motors()` with video-analysis decisions instead.

## Manual controls and telemetry

- `powershot_set_motors(m1, m2)` sets independent values and exits video/funscript modes.
- `powershot_set_video_motors(m1_enabled, m2_enabled)` applies the desktop video-analysis selection at the configured maximum intensity.
- `powershot_set_keon_position(position)` supplies the Keon/funscript position that scales video-analysis intensity (lower position = stronger; 100 = off).
- `powershot_set_browser_keon(position, active)` enables or disables the live-input mode described above.
- `powershot_set_max_intensity(value)` sets the shared playback-bar intensity ceiling (0–100).
- `powershot_get_status()` reports the current output levels and the video-analysis mode/M1/M2 selection flags separately, so the desktop debug overlay can show the selected motors even when intensity is zero.
- Battery is read about every 30 seconds and the battery characteristic is subscribed to for notifications. Notification text is retained for diagnostics but is not otherwise decoded.
- The worker polls at a 20 ms cadence. It performs BLE I/O, polls battery, consumes notification text, and writes only changed motor states.

The desktop Devices panel shows scan/connect/disconnect and battery, plus a **Show analysis debug** toggle. When enabled, a transparent diagnostic image appears at the top-right of the desktop video surface: the left-arrow image represents M1, the right-arrow image represents M2, both images are drawn in the same position when both motors are selected, and the no-arrow image represents neither motor. The overlay is hidden while VR mode or an OpenXR session is active. The selection image reflects the analysis decision, not the current output intensity, so it remains useful when the Keon position or shared maximum-intensity limit reduces output to zero.

The playback bar contains the one shared PowerShot maximum-intensity limit. The legacy Win32 harness retains its manual M1/M2 sliders for direct driver testing; it is a separate executable and does not provide the desktop video overlay. The auxiliary scanner is shared with PowerBlow, so only one of those devices can scan at a time.
