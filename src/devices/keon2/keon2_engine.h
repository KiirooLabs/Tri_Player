/*
 * devices/keon2/keon2_engine.h - Keon 2 BLE motion engine and media-clock scheduler.
 *
 * DESIGN / WHY ONE DEDICATED DEVICE WORKER
 * ----------------------------------------
 * BLE calls can block and the Keon's measured motion response is not a simple
 * distance/speed relationship: acceleration and minimum travel speed dominate
 * short movements. The engine therefore owns a dedicated worker that serializes
 * connection operations, writes, reads, calibration, and script scheduling. The
 * UI/video threads only publish intent (position, speed, or media time); they never
 * perform the device's ongoing GATT I/O. This also keeps calibration from colliding
 * with ordinary commands.
 *
 * COMMAND MODEL
 * ------------
 * keon2_start() / keon2_stop()
 *   Start the worker and initialize its synchronization state, then signal stop
 *   and join the worker. Start after app_log_init(); stop before tearing down the
 *   primary BLE backend. The worker can remain alive while the device is disconnected.
 *
 * keon2_disconnect()
 *   Requests the worker-owned BLE link be disconnected. It does not make the caller
 *   perform the transport teardown directly.
 *
 * keon2_move(pos, speed_byte)
 *   Publish a manual target position and speed byte. Position is normalized/clamped
 *   to the device range; the pending manual command is latest-wins rather than an
 *   unbounded queue, so stale UI slider values do not build up behind BLE latency.
 *
 * keon2_manual_start() / keon2_manual_stop()
 *   Start or stop a live position-action sequence on the device worker.
 *
 * keon2_manual_set_position(position)
 *   Append a timestamped live target to the Funscript scheduler. The engine
 *   uses the same onset compensation, travel-time model, interpolation, and
 *   streaming behavior used by script playback.
 *
 * keon2_manual_move_fast(position)
 *   Issue one maximum-speed endpoint move and pause live sequence scheduling
 *   until the requested position moves away from that endpoint.
 *
 * keon2_set_position_range(minimum, maximum)
 *   Map incoming 0-100 positions into the selected physical Keon travel range.
 *   Hold and calibration commands bypass the range so they can reach true endpoints.
 *
 * keon2_position_distance(position_a, position_b)
 *   Return the physical travel distance after applying the current position range.
 *   Use it when calculating command speed from source-domain positions.
 *
 * keon2_hold()
 *   Hold at the last measured/successfully sent position. It is safe to request
 *   from a worker thread and is used when another input source relinquishes control.
 *
 * keon2_set_enabled(enabled) / keon2_is_enabled()
 *   Enable or disable normal Keon motion output. Disabling discards pending manual
 *   commands, stops script/live-input movement, and requests a hold. Re-enabling
 *   resynchronizes script playback to the current media clock. Calibration is also
 *   blocked while disabled and stops if the output is disabled during a run.
 *
 * keon2_script_suspend() / keon2_get_last_position()
 *   Suspend the internal funscript scheduler so it cannot continue extrapolating an
 *   old media clock while another source controls the device, and query the last
 *   source-domain position successfully sent (or -1 when it is not yet known).
 *
 * keon2_set_with_response(yes)
 *   Selects the write mode preference. The default prefers write-without-response
 *   first for lower command latency when the characteristic supports it.
 *
 * SPEED / SCRIPT SCHEDULING
 * ------------------------
 * keon2_speed_byte(dist_units, dt_ms)
 *   Converts requested travel distance and allowed time into a device speed byte
 *   using measured travel/onset timing data. It chooses a value that can meet the
 *   requested timing within the measured model; do not replace it with a naive
 *   distance-divided-by-time mapping without re-measuring the device.
 *
 * keon2_script_set(actions, count)
 *   Installs a copy of the funscript action array. The caller may release its own
 *   Funscript after this succeeds; the engine owns its internal copy.
 *
 * keon2_clock(media_ms, playing)
 *   Publishes the player's current media timestamp and play state. Call during
 *   playback and on pause/seek/stop transitions. Between updates the engine
 *   extrapolates the clock; a sufficiently large difference from its extrapolated
 *   time is treated as a seek and the script position is resolved again.
 *
 * CALIBRATION / DIAGNOSTICS
 * ------------------------
 * keon2_calib_start() queues a calibration run on the same worker. Manual/script
 * commands wait until calibration completes so GATT operations never overlap.
 * keon2_calib_running(status, n) reports progress and optional status text.
 *
 * keon2_set_lead_ms(ms) / keon2_get_lead_ms()
 *   Applies a user timing trim to the media clock in addition to the engine's own
 *   measured write-to-motion compensation. It is fine adjustment against the video,
 *   not a replacement for the calibrated travel model.
 *
 * keon2_log_chars() logs discovered GATT characteristics/capability flags.
 * keon2_get_stats(stats) copies write duration/count/failure, battery, connection,
 * and output-enabled state.
 *
 * IMPORTANT CONTRACTS
 * -------------------
 * - All ongoing BLE read/write work is worker-owned and serialized.
 * - Script actions are copied on install; caller buffers need not remain alive.
 * - Call stop and join before ble_shutdown(); logging must still be initialized while
 *   the engine is stopping because it may emit final diagnostics.
 */
#ifndef KEON2_ENGINE_H
#define KEON2_ENGINE_H
#include <stddef.h>
#include <stdint.h>
#include "core/funscript.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    long last_us, max_us;
    long writes, failures;
    int battery;
    int battery_valid;
    int connected;
    int enabled;
} Keon2Stats;

int  keon2_start(void);
void keon2_stop(void);
void keon2_disconnect(void);


void keon2_move(int pos, int speed_byte);
void keon2_manual_start(void);
void keon2_manual_stop(void);
void keon2_manual_set_position(int position);
void keon2_manual_move_fast(int position);
void keon2_set_position_range(int minimum, int maximum);
void keon2_get_position_range(int *minimum, int *maximum);
int  keon2_position_distance(int position_a, int position_b);
void keon2_hold(void);
void keon2_set_enabled(int enabled);
int  keon2_is_enabled(void);
void keon2_script_suspend(void);
int  keon2_get_last_position(void);
void keon2_set_with_response(int yes);

uint8_t keon2_speed_byte(int dist_units, uint32_t dt_ms);

int  keon2_script_set(const FunscriptAction *a, size_t n);
void keon2_clock(int64_t media_ms, int playing);
void keon2_calib_start(void);
int  keon2_calib_running(char *status, size_t n);
void keon2_set_lead_ms(int ms);
int  keon2_get_lead_ms(void);
void keon2_log_chars(void);
void keon2_get_stats(Keon2Stats *s);

#ifdef __cplusplus
}
#endif

#endif
