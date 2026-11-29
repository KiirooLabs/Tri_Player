/* devices/keon2/keon2_engine.h - Keon 2 driver (Windows).
 *
 * Owns ALL BLE writes/reads after connect, on one worker thread, so the GUI /
 * video thread never blocks on Bluetooth. Three ways to drive it:
 *
 *   keon2_move(pos, speed)            manual command, latest-wins, non-blocking
 *   keon2_script_set + keon2_clock      funscript playback slaved to the media clock
 *   keon2_calib_start                 speed-byte calibration run -> keon2_calib.csv
 *
 * Packet (from your captures):  03 01 <speed_byte> <pos 0..99>
 *   - pos is clamped (not scaled) to 99.
 *   - speed_byte is a VELOCITY (measured): ~66 mm/s floor for bytes <= 12, rising
 *     to ~475 mm/s at 99 for long strokes. Short strokes are accel-limited, so the
 *     engine uses a measured travel-time table, not distance/speed. Slow segments
 *     are streamed as small waypoints because of the floor.
 *
 * Link with winmm.lib. Call keon2_start() after app_log_init(); it idles while
 * disconnected. Logging goes through core/log.h with the tag "keon2".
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
    long last_us, max_us;     /* duration of ble_write() calls */
    long writes, failures;
    int battery;
    int battery_valid;
} Keon2Stats;

int  keon2_start(void);                       /* 0 = ok */
void keon2_stop(void);                        /* joins thread, flushes log */
void keon2_disconnect(void);                  /* requests disconnect on the BLE worker */

/* manual */
void keon2_move(int pos, int speed_byte);     /* pos 0..100, speed 1..99 */
/* Hold at the measured current position; safe to call from a worker thread. */
void keon2_hold(void);
/* Suspend the internal funscript clock before another source takes control. */
void keon2_script_suspend(void);
/* Last position successfully sent to the device, or -1 if not yet known. */
int  keon2_get_last_position(void);
void keon2_set_with_response(int yes);        /* default 0: write-without-response first */

/* speed mapping */
uint8_t keon2_speed_byte(int dist_units, uint32_t dt_ms);

/* funscript: array is copied. */
int  keon2_script_set(const FunscriptAction *a, size_t n);
/* Report the player's current position. Call on every frame/tick while
 * playing, and on pause/seek/stop. Between calls the engine extrapolates, so
 * sparse updates are fine. A jump larger than ~250 ms from the extrapolated
 * time is treated as a seek and the script position is re-resolved. */
void keon2_clock(int64_t media_ms, int playing);

/* calibration: runs on the worker; scripts/manual moves wait until it ends. */
void keon2_calib_start(void);
int  keon2_calib_running(char *status, size_t n);   /* returns 1 while running */

/* Trim (ms) added to the media clock. The engine already compensates each
 * command for the device's measured write-to-motion delay, so this is for
 * fine adjustment against the picture: raise it if the device lags, lower it
 * if it runs ahead. Default 0. */
void keon2_set_lead_ms(int ms);
int  keon2_get_lead_ms(void);
void keon2_log_chars(void);                       /* logs GATT characteristics + write flags */

void keon2_get_stats(Keon2Stats *s);

#ifdef __cplusplus
}
#endif

#endif /* KEON2_ENGINE_H */
