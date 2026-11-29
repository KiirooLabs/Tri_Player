/* devices/powershot/powershot_engine.h - Kiiroo PowerShot auxiliary BLE driver. */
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
/* Keon/funscript position controls video-analysis intensity: lower = stronger. */
void powershot_set_keon_position(int position);
/* Secondary mode for browser-driven Keon motion: both motors, position-scaled. */
void powershot_set_browser_keon(int position, int active);
void powershot_set_funscript_position(int position, int enabled);
/* One shared 0..100 ceiling for video-analysis/funscript output on both motors. */
void powershot_set_max_intensity(int intensity);
void powershot_get_status(PowerShotStatus *out);

#ifdef __cplusplus
}
#endif

#endif
