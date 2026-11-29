/* ble/ble_aux.h - independent BLE connections for non-Keon devices.
 *
 * The original ble_backend.h API remains the dedicated Keon fast path.
 * This API owns a separate scanner and any number of additional BLE links,
 * allowing PowerBlow / PowerShot devices to connect without changing the
 * Keon's WinRT connection settings or worker path.
 */
#ifndef BLE_AUX_H
#define BLE_AUX_H
#include <stddef.h>
#include <stdint.h>
#include "ble/ble_backend.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BleAuxConnection BleAuxConnection;

typedef struct {
    char name[64];
    char addr[48];
    int rssi;
} BleAuxDev;

int  ble_aux_init(char *err, size_t en);
void ble_aux_thread_init(void);
void ble_aux_thread_uninit(void);
void ble_aux_shutdown(void);
int  ble_aux_scan_start(char *err, size_t en);
int  ble_aux_scan_stop(char *err, size_t en);
int  ble_aux_scan_results(BleAuxDev *out, int max);

/* index refers to the latest ble_aux_scan_results() list. */
int  ble_aux_connect(int index, BleAuxConnection **out, char *err, size_t en);
void ble_aux_disconnect(BleAuxConnection *conn);
int  ble_aux_is_connected(BleAuxConnection *conn);
int  ble_aux_connected_addr(BleAuxConnection *conn, char *out, size_t n);
int  ble_aux_list_chars(BleAuxConnection *conn, BleChar *out, int max);
int  ble_aux_write(BleAuxConnection *conn, const char *svc, const char *chr,
                   const uint8_t *data, size_t n, int with_response,
                   char *err, size_t en);
int  ble_aux_read(BleAuxConnection *conn, const char *svc, const char *chr,
                  uint8_t *out, size_t max, size_t *got, char *err, size_t en);
int  ble_aux_subscribe(BleAuxConnection *conn, const char *svc, const char *chr,
                       char *err, size_t en);
int  ble_aux_poll_notify(BleAuxConnection *conn, char *line, size_t n);

#ifdef __cplusplus
}
#endif
#endif
