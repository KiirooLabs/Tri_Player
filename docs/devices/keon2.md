# Kiiroo Keon 2



**Implementation status:** The BLE protocol and motion model were measured on a physical unit and are integrated in `src/devices/keon2/keon2_engine.c`. The driver supports manual positioning, media-clock-synchronised funscript playback, calibration, battery reporting, and a best-effort hold on pause/stop.



## BLE identification



- Advertised name: `KEON2` on a stock unit.

- The match name is configurable with CMake variable `KEON_DEVICE_NAME` (default: `KEON2`). Set it if your unit has been renamed.

- Custom service: `00001400-0000-1000-8000-00805f9b34fb`.



| Characteristic | Declared properties | Use |
| --- | --- | --- |
| `1801` | write, notify | Command channel |
| `1601` | read, write | 18-byte status block |
| `2A19` | read, write, notify | Battery percentage |
| `2A25`, `2A26` | read | Serial / firmware strings |
| `1701`, `1702`, `1802`, `1803`, `1804`, `1901`, `2A01` | various | Not currently used by the driver |



All short UUIDs above use the Bluetooth base UUID `0000xxxx-0000-1000-8000-00805f9b34fb`.



## Motion command



The driver writes four bytes to characteristic `1801`:



```text

03 01 <speed> <position>

```



-  `position` is `0..99`. A requested position of 100 is clamped to 99; it is not rescaled.

-  `speed` is `1..99` and behaves as a velocity setting. A new command retargets the actuator immediately from its current position.

- Commanded position units are approximately millimetres plus 3.5. Commands 25, 50, and 99 settle at roughly 21, 47, and 95 mm. Measured full travel is about 95–96 mm.



The measured long-stroke 10–90% speed model is:



| Speed byte | 2–12 | 16 | 24 | 32 | 48 | 64 | 99 |


| Approx. mm/s | 66 | 84 | 122 | 158 | 224 | 284 | 475 |



Bytes 2–12 share the same measured speed floor. Short strokes are acceleration/deceleration limited, so the engine uses measured 10–90% travel-time tables for 25-, 50-, and 99-unit moves rather than a simple distance/speed calculation. It interpolates between those measurements. When a script segment is slower than the device can travel in one command, the engine streams waypoints at approximately 50 ms intervals using the floor speed.



### Write mode and latency compensation



- The native Windows WinRT backend defaults to ATT Write Without Response. This is configurable at runtime through `keon2_set_with_response()`.

- Write Without Response is accepted by the WinRT path even though the characteristic declaration only lists `write`.

- Measured write-to-first-motion delay is about 40 ms at speed bytes 48 and above, 50–65 ms at 24–32, about 106 ms at 16, and 120–165 ms at the floor. The driver sends commands early using a per-speed onset table. `keon2_set_lead_ms()` adds a user trim on top of this compensation (clamped by the engine to −200..600 ms; default 0).

- Windows accepted `RequestPreferredConnectionParameters(ThroughputOptimized)` for the Keon connection.



Other observed packets not used by this driver include the FeelConnect oscillation packet `04 00 XX XX 63` (middle field not decoded) and the older Buttplug packet `03 00 speed position`.



## Status and pause behaviour



Characteristic `1601` returns an 18-byte status block. The engine uses it for calibration and pause/stop positioning, not per-frame feedback:



| Byte(s) | Current interpretation |



| `b9` | Position in mm (approximately 0–95/96) |
| --- | --- |
| `b10:b11` | Big-endian fine position; observed relation is approximately `(value - 53) / 3` mm |
| `b5`, `b6` | Temperature-like values; interpretation is unconfirmed |
| `b1` | Slowly decaying value after motion; meaning is unconfirmed |
| `b0 = 0x40`, `b14 = 0x01` | Constant in the captures so far |



Status reads take approximately 30–120 ms. No dedicated stop command is known. When playback changes from playing to paused/stopped, the driver reads the current position and commands a hold there. If the read fails, it falls back to the last successfully commanded position. This is a best-effort hold, not a hardware stop command.



The driver reads battery characteristic `2A19` about every 10 seconds while connected. Battery validity/value and BLE write timing/failure counters are exposed through `keon2_get_stats()`; the current desktop Devices panel displays the battery level.



## Driver and UI integration



- The Keon owns the original `ble_backend` connection path; the auxiliary-device scanner/pool is not used for it.

- One Keon worker owns BLE reads/writes after connection. UI, playback, and video threads submit commands or media-clock updates and do not perform GATT I/O directly.

-  `keon2_move(position, speed)` submits a latest-wins manual move. It is also what live Buttplug input uses (see below).

-  `keon2_script_suspend()`, `keon2_hold()` and `keon2_get_last_position()` support live-input arbitration: `live_input` suspends the script scheduler, reads the last known position, drives the Keon with `keon2_move()`, and on Stop or disconnect calls `keon2_hold()` before script control is released.

-  `keon2_script_set(actions, count)` copies the funscript actions; `keon2_clock(media_ms, playing)` advances playback against the media clock. A discrepancy greater than about 250 ms from the extrapolated clock triggers a resync after seek/scrub.

- The desktop Devices panel exposes a manual position slider and battery status. The legacy `Tri_Player` Win32 harness also exposes calibration and lead-trim controls; those controls are not part of the current desktop device card.



## Live Buttplug input



A local Buttplug (MessageVersion 3) client can drive the Keon through the app's loopback WebSocket server (`src/net/buttplug_server.cpp`, default port 12345). While live input is active, funscript playback does not publish its media clock to the Keon. Each `LinearCmd` position/duration is converted to a target position and the speed byte needed to arrive on time (`keon2_speed_byte()`), and the user latency trim in `live_input` applies on top of the driver's own onset compensation. See the live-input section of [ARCHITECTURE.md](../ARCHITECTURE.md) for the full flow.



## Calibration



`keon2_calib_start()` queues calibration on the Keon worker. The run tests three travel distances (`99`, `50`, `25`) against eleven speed bytes (`02`, `04`, `06`, `08`, `0C`, `10`, `18`, `20`, `30`, `40`, `63`). It homes before each stroke and reads the status characteristic during motion. It writes:



-  `keon2_calib.csv`: raw timing and position samples.

-  `keon2_calib_summary.csv`: final position and interpolated 10–90% travel times.



Run calibration from the legacy harness or another caller of the driver API, and repeat it after device firmware changes. The current desktop device card does not expose a calibration button.



## Remaining unknowns



- Exact meanings of status bytes `b1`, `b5`, `b6`, and `b14`.

- Meaning of notifications on `1801`, `1702`, `1804`, and `1901`.

- Motion behaviour below the measured 25-unit stroke, where the model extrapolates with a square-root curve.

- Whether firmware provides a true stop/hold command separate from reading the position and issuing a new target.
