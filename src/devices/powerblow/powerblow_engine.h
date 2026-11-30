/*
 * devices/powerblow/powerblow_engine.h - PowerBlow R1 auxiliary BLE control engine.
 *
 * DESIGN / WHY THIS DRIVER DOES NOT REUSE THE KEON ENGINE
 * ------------------------------------------------------
 * PowerBlow has a different GATT protocol and a different control model from the
 * Keon linear actuator. The scheduler supplies a normalized Keon/funscript position
 * as a reference; this engine maps that reference to PowerBlow intensity, release,
 * and its own safety cooldown. Keeping those rules here prevents device-specific
 * suction timing and protocol bytes from leaking into the shared script scheduler.
 *
 * PowerBlowStatus
 *   Snapshot of connection state, reference position, requested intensity, release
 *   state, safety-cooldown state, battery validity/value, accumulated active time,
 *   latest status text, and last notification text. Treat it as copied status, not
 *   as access to the worker's internal state.
 *
 * LIFECYCLE AND CONNECTION
 * ------------------------
 * powerblow_start() / powerblow_stop()
 *   Initialize the auxiliary BLE transport, synchronization primitives, and device
 *   worker; then stop/join the worker and release its transport resources. Start
 *   once during device-window initialization and stop before auxiliary BLE teardown.
 *
 * powerblow_scan_start(err, n) / powerblow_scan_stop(err, n) /
 * powerblow_scan_results(out, max)
 *   Forward scan control/results to the auxiliary BLE scanner. The selected scan
 *   index is temporary and refers to the most recent result list.
 *
 * powerblow_connect(scan_index, err, n) / powerblow_disconnect() /
 * powerblow_is_connected()
 *   Establish or tear down this driver's own BleAuxConnection and expose link state.
 *   Connection setup includes protocol initialization and notification subscription;
 *   disconnect releases the device's connection handle through the worker/I/O lock.
 *
 * CONTROL INPUTS
 * --------------
 * powerblow_set_keon_position(position)
 *   Publishes the reference position from Keon/funscript/live motion. The driver maps
 *   the lower half of the stroke to stronger suction, tapers output toward the upper
 *   region, and releases above its active threshold. This mapping is intentionally
 *   PowerBlow-specific; the caller does not send raw motor protocol values.
 *
 * powerblow_set_max_intensity(intensity)
 *   Sets a 0..100 ceiling applied after position-to-intensity mapping. It limits the
 *   requested output without changing the shared source position.
 *
 * powerblow_get_status(out)
 *   Copies a synchronized PowerBlowStatus snapshot for the UI/debug overlay.
 *
 * SAFETY / WORKER BEHAVIOR
 * -----------------------
 * The worker serializes GATT writes and notification polling, periodically refreshes
 * intensity, and polls battery state. Suction-active time accumulates across brief
 * inactive gaps; a sustained inactive interval resets the accumulation. Reaching
 * the driver's active-time limit initiates a cooldown during which output is released.
 * Keep this safety state inside the driver and do not bypass it with direct GATT writes.
 */
#ifndef POWERBLOW_ENGINE_H
#define POWERBLOW_ENGINE_H
#include <stddef.h>
#include "ble/ble_aux.h"

#ifdef __cplusplus
extern "C" {
#endif

#define POWERBLOW_MAX_DEVS 64

typedef struct {
    int connected;
    int keon_position;
    int intensity;
    int released;
    int safety_cooldown;
    int battery;
    int battery_valid;
    unsigned long long active_ms;
    char status[160];
    char last_notify[160];
} PowerBlowStatus;

int  powerblow_start(void);
void powerblow_stop(void);
int  powerblow_scan_start(char *err, size_t n);
int  powerblow_scan_stop(char *err, size_t n);
int  powerblow_scan_results(BleAuxDev *out, int max);
int  powerblow_connect(int scan_index, char *err, size_t n);
void powerblow_disconnect(void);
int  powerblow_is_connected(void);
void powerblow_set_keon_position(int position);
void powerblow_set_max_intensity(int intensity);
void powerblow_get_status(PowerBlowStatus *out);

#ifdef __cplusplus
}
#endif

#endif
