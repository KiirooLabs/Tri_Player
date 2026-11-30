/*
 * ble/ble_backend.h - Platform-neutral C interface to the primary BLE backend.
 *
 * DESIGN / WHY A C-STYLE BACKEND BOUNDARY
 * --------------------------------------
 * Device code should describe BLE operations using plain C structs, UUID strings,
 * buffers, and status codes-not Windows C++/WinRT types. The Windows backend can
 * therefore be replaced without rewriting the Keon driver, and C modules can call
 * it without depending on C++ ABI details. This primary path remains a single
 * active connection for the Keon 2; PowerBlow and PowerShot use ble_aux.h instead
 * so adding independent links does not alter the Keon's existing fast path.
 *
 * TYPES AND FLAGS
 * --------------
 * BleDev is one discovered device (name, address, signal strength). BleChar is a
 * discovered GATT characteristic (service UUID, characteristic UUID, capability
 * flags). BLE_READ, BLE_WRITE_REQ, BLE_WRITE_CMD, BLE_NOTIFY, and BLE_INDICATE
 * describe what the characteristic advertises; they are not device commands.
 * BLE_MAX_DEVS and BLE_MAX_CHARS are caller-side buffer limits for this backend.
 *
 * LIFECYCLE AND SCANNING
 * ---------------------
 * ble_init(err, en) / ble_shutdown()
 *   Initialize the platform adapter and release scanner/connection resources.
 *   Initialize before scanning or connecting; shut down after the Keon worker exits.
 *
 * ble_scan_start(err, en) / ble_scan_stop(err, en)
 *   Begin or end asynchronous advertisement discovery. Starting a scan refreshes
 *   the discovered list; the function does not block until a device is found.
 *
 * ble_scan_results(out, max)
 *   Copies discovered entries and returns a count. The returned list is a snapshot;
 *   its zero-based index is the temporary handle used by ble_connect(). The backend
 *   keeps the snapshot stable while connected so its indices are not invalidated by
 *   ongoing advertisements.
 *
 * ble_connect(index, err, en) / ble_disconnect()
 *   Open the selected link and discover its GATT characteristics, or tear it down.
 *   Connection setup blocks for roughly the discovery interval, so call it from
 *   the device-operation worker rather than the UI thread.
 *
 * ble_is_connected() / ble_connected_addr(out, n)
 *   Cheap connection-state and address queries. ble_is_connected() is intended to
 *   be safe for frequent polling because it does not make a WinRT call.
 *
 * GATT AND NOTIFICATION OPERATIONS
 * -------------------------------
 * ble_list_chars(out, max)
 *   Copies the connected device's characteristic list, including capability flags.
 *
 * ble_write(svc, chr, data, n, with_response, err, en)
 *   Writes bytes to a characteristic, selecting write-with-response or
 *   write-without-response according to the caller's requested mode/capabilities.
 *
 * ble_read(svc, chr, out, max, got, err, en)
 *   Reads a characteristic into the caller's buffer and reports the actual byte count.
 *
 * ble_subscribe(svc, chr, err, en)
 *   Subscribes to notification/indication updates for a characteristic.
 *
 * ble_poll_notify(line, n)
 *   Drains one queued notification into the caller's text buffer. Returns 1 when a
 *   notification was delivered and 0 when the queue is empty. Notifications arrive
 *   on a platform callback thread, but driver logic should consume them by polling.
 *
 * ble_backend_note(out, n)
 *   Drains one queued backend diagnostic note (for example, a connection-parameter
 *   result). Returns 1 when a note was copied and 0 when none is pending.
 *
 * RETURN / THREAD CONTRACT
 * ------------------------
 * Ordinary int-returning operations use 0 for success and nonzero for failure;
 * optional err buffers receive a readable explanation. Scan/characteristic list
 * functions return counts, while the two poll functions use 1/0 as documented.
 * Scan control/results belong to the UI side; connect and ongoing GATT activity
 * belong to the device-operation/Keon worker. Keep platform callbacks out of driver
 * state mutation and motor I/O.
 */
#ifndef BLE_BACKEND_H
#define BLE_BACKEND_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BLE_MAX_DEVS  64
#define BLE_MAX_CHARS 160

typedef struct { char name[64]; char addr[48]; int rssi; } BleDev;

enum { BLE_READ = 1, BLE_WRITE_REQ = 2, BLE_WRITE_CMD = 4, BLE_NOTIFY = 8, BLE_INDICATE = 16 };
typedef struct { char svc[40]; char chr[40]; unsigned flags; } BleChar;

int  ble_init(char *err, size_t en);
void ble_shutdown(void);

int  ble_scan_start(char *err, size_t en);
int  ble_scan_stop(char *err, size_t en);
int  ble_scan_results(BleDev *out, int max);

int  ble_connect(int index, char *err, size_t en);
void ble_disconnect(void);
int  ble_is_connected(void);
int  ble_connected_addr(char *out, size_t n);
int  ble_list_chars(BleChar *out, int max);

int  ble_write(const char *svc, const char *chr, const uint8_t *data, size_t n,
               int with_response, char *err, size_t en);
int  ble_read(const char *svc, const char *chr, uint8_t *out, size_t max, size_t *got,
              char *err, size_t en);
int  ble_subscribe(const char *svc, const char *chr, char *err, size_t en);
int  ble_poll_notify(char *line, size_t n);
int  ble_backend_note(char *out, size_t n);

#ifdef __cplusplus
}
#endif

#endif
