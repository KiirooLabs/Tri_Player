/*
 * ble/ble_aux.h - Multi-connection BLE transport for auxiliary devices.
 *
 * DESIGN / WHY IT IS SEPARATE FROM ble_backend.h
 * ----------------------------------------------
 * The original ble_backend.h path is intentionally retained for the Keon 2,
 * whose established single-link worker and low-latency connection configuration
 * should not be disturbed by adding more devices. PowerBlow and PowerShot use
 * this independent connection pool instead. This avoids forcing three device
 * engines through a new shared connection abstraction or changing the Keon's
 * timing-sensitive transport behavior.
 *
 * CONNECTION / DATA TYPES
 * -----------------------
 * BleAuxConnection
 *   Opaque, backend-owned connection object. A successful ble_aux_connect()
 *   returns one handle; the caller must eventually pass that exact handle to
 *   ble_aux_disconnect(). Do not copy the object or free it directly.
 *
 * BleAuxDev
 *   Scan result snapshot: advertised name, formatted Bluetooth address, and
 *   RSSI. The array is caller-owned; functions fill up to the supplied capacity.
 *
 * INITIALIZATION AND THREADING
 * ----------------------------
 * ble_aux_init() / ble_aux_shutdown()
 *   Initialize and release the auxiliary BLE subsystem. Init is reference-counted
 *   so the two auxiliary drivers can share the scanner/backend lifetime.
 *
 * ble_aux_thread_init() / ble_aux_thread_uninit()
 *   Establish and release the WinRT apartment for a worker thread that performs
 *   BLE work. Call on the same thread that will use the thread-scoped WinRT API.
 *
 * SCANNING AND CONNECTIONS
 * ------------------------
 * ble_aux_scan_start() / ble_aux_scan_stop()
 *   Start or stop active BLE advertisement discovery. Errors are returned through
 *   the optional text buffer; these functions do not select a device themselves.
 *
 * ble_aux_scan_results(out, max)
 *   Copies the current scan snapshot to the caller and returns the number of
 *   entries copied. The index passed to ble_aux_connect() refers to this latest
 *   result snapshot, not to a permanent device identifier. Refresh the list and
 *   selection together when a new scan is started.
 *
 * ble_aux_connect(index, out, err, en)
 *   Resolves the selected snapshot entry, opens the BLE link, discovers GATT
 *   services/characteristics, and returns a new opaque connection handle. The
 *   operation performs synchronous WinRT discovery and must not run on the UI
 *   render thread.
 *
 * ble_aux_disconnect(conn) / ble_aux_is_connected(conn) /
 * ble_aux_connected_addr(conn, out, n)
 *   Close a specific auxiliary link, query its link state, or retrieve its stable
 *   address. Multiple handles may coexist; each driver owns its own handle.
 *
 * GATT OPERATIONS
 * ---------------
 * ble_aux_list_chars(conn, out, max)
 *   Copies discovered characteristic UUIDs and read/write/notify capability flags.
 *
 * ble_aux_write() / ble_aux_read()
 *   Perform a characteristic write or read on the supplied connection. Service
 *   and characteristic identifiers are UUID strings; data buffers belong to the
 *   caller. Return 0 on success and nonzero on failure, with details in err.
 *
 * ble_aux_subscribe() / ble_aux_poll_notify()
 *   Subscribe to a characteristic and drain queued notification text later from
 *   the owning device worker. The notification callback only queues data; it does
 *   not run device state transitions or motor commands on the WinRT callback thread.
 *
 * IMPORTANT CONTRACTS
 * -------------------
 * - Do not use a scan index after replacing the scan-results snapshot.
 * - Serialize I/O and disconnect for a given handle in its owning device engine.
 * - Disconnect every returned handle before ble_aux_shutdown().
 * - Keep WinRT callbacks lightweight; process their queued notifications on a
 *   device worker where driver state and BLE writes are serialized.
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
