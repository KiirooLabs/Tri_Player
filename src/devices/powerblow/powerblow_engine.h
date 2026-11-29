/* devices/powerblow/powerblow_engine.h - PowerBlow R1 auxiliary BLE driver. */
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
