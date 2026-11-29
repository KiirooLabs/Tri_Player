# Kiiroo PowerBlow R1

**Implementation status:** The initial control protocol is decoded and the driver is integrated. Physical-device validation is still required. The software's timed release is a protective control in the driver, not a certified safety system or a substitute for supervised testing.

## BLE identification

- Advertised name: `PowerBlow R1`.
- The device uses an auxiliary BLE connection from `ble_aux`; it does not share the Keon's legacy BLE connection.
- ATT MTU observed in the original capture: 256.

| Service | Characteristic | Declared properties | Use |
| --- | --- | --- | --- |
| `180F` | `2A19` | read, notify | Battery percentage |
| `1400` | `1401` | write, notify | Suction intensity refresh |
| `1400` | `1402` | write, notify | Release / reactivate |
| `1500` | `1500` | notify | Not used by the driver |
| `1600` | `1601` | write, notify | Start / stop control |
| `1600` | `1602` | read | Not used by the driver |
| `1700` | `1701` | write | Not used by the driver |
| `1700` | `1702` | read, write, notify | Not used by the driver |
| `1900` | `1901` | read | Not used by the driver |
| `1900` | `1902` | write | Initialization |
| `1900` | `1903` | read, notify | Notification channel |

All observed app writes use ATT Write Request / Write With Response.

## Decoded writes

Short UUIDs below use the Bluetooth base UUID `0000xxxx-0000-1000-8000-00805f9b34fb`.

| Target | Payload | Meaning |
| --- | --- | --- |
| `1900/1902` | `00 32 00 00 00` | Initialization |
| `1600/1601` | `FF 00 00 00` | Start control |
| `1600/1601` | `00 FF 00 00` | Stop control |
| `1400/1402` | `00 04` | Reactivate suction |
| `1400/1402` | `FF 04` | Release suction and remain released |
| `1400/1401` | `XX 04` | Set / refresh suction level |

The intensity byte is derived from the requested percentage as:

```text
127 + round(128 * percent / 100)
```

The driver therefore sends `9F 04` at 25%, `BF 04` at 50%, and `FF 04` at 100%. While suction is active, it refreshes the intensity about every 120 ms. A 0% intensity request is not treated as the release command; release is explicit and stateful.

On connect the driver subscribes to battery, `1401`, `1402`, `1601`, and `1903`, then sends initialization, start-control, and release commands in that order. On disconnect it attempts release first, sends the stop-control packet, and then closes the BLE link.

## Funscript-driven output

When a matching `.funscript` sidecar is loaded, the current desktop playback scheduler sends PowerBlow the interpolated script position (0 = bottom, 100 = top). Without a loaded script, the scheduler leaves the target at the released/top position. While live Buttplug input is active, the interpolated Keon position from `live_input` is supplied to `powerblow_set_keon_position()` instead of the funscript position; the mapping below, the Max Intensity ceiling and the timed-release protection apply unchanged. The engine maps the script position to suction intensity:

- Positions 0–50: intensity decreases from 100% to 50% as the Keon rises.
- Positions 51–75: intensity decreases from approximately 48% to 1%.
- Positions 76–100: suction is explicitly released.

The requested intensity is then scaled by the **PowerBlow Max Intensity** control in the desktop playback bar. The engine refreshes intensity while active and sends the release/reactivate command only when the release state changes (with a retry guard to avoid rapid repeated writes).

## Timed release protection

The driver accumulates time whenever suction is actually requested (a non-zero output after maximum-intensity scaling), regardless of the requested intensity percentage. Once accumulated suction-active time reaches 5 seconds, it forces a 2-second release cooldown. During cooldown, the script cannot reactivate suction. After cooldown, the timer is reset and output follows the current script position again.

A no-suction period must persist continuously for 2 seconds before it clears accumulated active time. Short release gaps do not add time to the timer and do not reset it, so quick releases in succession cannot be used to avoid the 5-second limit. The rule is implemented in `process_position_locked()` in `src/devices/powerblow/powerblow_engine.c`.

This limit is a software behaviour only. It does not detect contact, pressure, temperature, device faults, or user condition and must not be treated as a validated physical safety guarantee.

## Driver and UI integration

- `powerblow_engine.c/.h` owns one `BleAuxConnection` and one worker. The worker handles BLE writes, battery reads, and notifications; it loops at a 20 ms cadence.
- Battery is polled approximately every 10 seconds and is also updated from a notification when a `2A19` value is present. Other notifications are retained as diagnostic text but are not decoded.
- The desktop Devices panel shows connection state, battery, current Keon position, requested intensity, and whether suction is active/released or in safety cooldown.
- The desktop playback bar exposes the PowerBlow Max Intensity slider. The device card itself is for scan/connect/disconnect and live status.
- PowerBlow and PowerShot share the auxiliary scanner. The desktop serializes connection operations and allows only one auxiliary scan at a time.

## Validation still required

Before normal use, verify initialization, start, release/reactivate, and intensity writes with a safe test setup and without a body attachment. Confirm the timed-release cycle and that disconnect consistently leaves the device released. Validate physical output and reconnect behaviour against the actual unit; code integration alone does not establish hardware safety.
