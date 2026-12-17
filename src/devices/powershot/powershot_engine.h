/*
 * devices/powershot/powershot_engine.h - PowerShot auxiliary BLE motor engine.
 *
 * DESIGN / WHY MOTOR POLICY LIVES IN THIS DRIVER
 * ----------------------------------------------
 * PowerShot has two independently controlled motors and accepts several high-level
 * control sources: manual levels, video-analysis motor selection, funscript position,
 * and Browser-driven Keon position. The caller should identify the source/mode and
 * reference position; this engine owns the conversion to device intensity, mode
 * exclusivity, minimum active level, and the shared maximum ceiling. That keeps
 * PowerShot protocol and motor policy out of the video analyzer, UI, and scheduler.
 *
 * PowerShotStatus
 *   Snapshot of connection state, current motor levels, video-mode selection flags,
 *   battery validity/value, human-readable status, and latest notification. It is
 *   a copied view of worker state, not a synchronization primitive.
 *
 * LIFECYCLE / BLE
 * --------------
 * powershot_start() / powershot_stop()
 *   Initialize auxiliary BLE, locks, and the PowerShot worker; stop/join the worker
 *   and release the transport during teardown.
 *
 * powershot_scan_start(), powershot_scan_stop(), powershot_scan_results()
 *   Expose auxiliary BLE discovery for the selector. Scan indices are tied to the
 *   latest scan-result snapshot.
 *
 * powershot_connect(scan_index, err, n) / powershot_disconnect() /
 * powershot_is_connected()
 *   Open/close the driver's own BLE handle, configure battery notifications, and
 *   send an initial zero-motor command before reporting a successful connection.
 *   Disconnect sends zero output before dropping the link.
 *
 * MOTOR CONTROL PATHS
 * -------------------
 * powershot_set_motors(motor1, motor2)
 *   Direct/manual 0..100 levels for each motor, scaled by the shared maximum-intensity
 *   ceiling. Selecting this path clears the other automatic modes so two sources
 *   cannot overwrite each other.
 *
 * powershot_set_video_motors(motor1_enabled, motor2_enabled)
 *   Selects which motor(s) are driven by the current video-analysis result. The
 *   actual level is derived from the latest Keon/funscript reference position.
 *
 * powershot_set_keon_position(position)
 *   Updates the shared 0..100 position reference. In video mode, the driver maps
 *   lower positions to stronger output and refreshes the enabled motor levels.
 *
 * powershot_set_funscript_position(position, enabled)
 *   Selects the script-driven motor pattern and updates it from the normalized
 *   funscript position. Disabling this source clears its output and releases control
 *   to the caller's next selected mode.
 *
 * powershot_set_browser_keon(position, active)
 *   Secondary Browser/live-input mode: drives both motors from the Keon position
 *   reference while active, with its own upper-position cutoff and the same maximum
 *   intensity ceiling. It is separate from video analysis and funscript mode.
 *
 * powershot_set_max_intensity(intensity)
 *   Sets the common 0..100 output ceiling for all motor-control paths. The ceiling
 *   is applied within the engine whenever a new motor command is published.
 *
 * powershot_get_status(out)
 *   Copies current state for the Devices UI and diagnostics.
 *
 * IMPORTANT CONTRACTS
 * -------------------
 * - Motor commands are serialized by the PowerShot worker; setters publish desired
 *   state rather than performing BLE writes on the caller's thread.
 * - Select one high-level source at a time; setters intentionally switch modes.
 * - Battery polling/notifications are handled by the worker, not by the UI.
 * - Keep zero-output behavior on connect/disconnect and do not bypass the max ceiling.
 */
#ifndef POWERSHOT_ENGINE_H
#define POWERSHOT_ENGINE_H

#include <stddef.h>
#include "ble/ble_aux.h"

#ifdef __cplusplus
extern "C" {
#endif

#define POWERSHOT_MAX_DEVS 64

typedef struct
{
    int connected;
    int motor1;
    int motor2;
    int video_mode;
    int video_motor1_enabled;
    int video_motor2_enabled;
    int battery;
    int battery_valid;
    char status[160];
    char last_notify[160];
} PowerShotStatus;

int  powershot_start(void);
void powershot_stop(void);
int  powershot_scan_start(char *err, size_t n);
int  powershot_scan_stop(char *err, size_t n);
int  powershot_scan_results(BleAuxDev *out, int max);
int  powershot_connect(int scan_index, char *err, size_t n);
void powershot_disconnect(void);
int  powershot_is_connected(void);
void powershot_set_motors(int motor1, int motor2);
void powershot_set_video_motors(int motor1_enabled, int motor2_enabled);
void powershot_set_keon_position(int position);
void powershot_set_browser_keon(int position, int active);
void powershot_set_funscript_position(int position, int enabled);
void powershot_set_max_intensity(int intensity);
void powershot_get_status(PowerShotStatus *out);

#ifdef __cplusplus
}
#endif

#endif
